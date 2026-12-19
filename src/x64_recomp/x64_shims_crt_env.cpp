// UCRT api-ms-win-crt-environment-l1-1-0 for PE32+ guests (see the header). One "NAME=value" table backs the CRT calls and
// kernel32's Get/SetEnvironmentVariable, so a value set through either side is seen by the other.

#include "macky/x64_recomp/x64_shims_crt_env.hpp"

#include <cctype>
#include <map>
#include <memory>
#include <utility>

namespace macky {

namespace {

using R = X64CpuState;
constexpr int kEInval = 22, kERange = 34;
constexpr uint32_t kErrorInvalidParameter = 87, kErrorEnvvarNotFound = 203;
constexpr uint64_t kTebLastErrorOff = 0x68;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

std::string Low(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string Narrow(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) s.push_back(c < 0x100 ? static_cast<char>(c) : '?');
    return s;
}
std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w.push_back(static_cast<char16_t>(c));
    return w;
}

template <class S>
S ReadRaw(const X64HybridExecutor& e, uint64_t va) {
    using C = typename S::value_type;
    S s;
    for (size_t i = 0; i < 0x8000; ++i) {
        C c = 0;
        if (!e.ReadMem(va + i * sizeof(C), &c, sizeof(C)) || c == 0) break;
        s.push_back(c);
    }
    return s;
}
template <class S>
S FromNarrow(const std::string& s);
template <> std::string FromNarrow<std::string>(const std::string& s) { return s; }
template <> std::u16string FromNarrow<std::u16string>(const std::string& s) { return Widen(s); }
std::string ToNarrow(const std::string& s) { return s; }
std::string ToNarrow(const std::u16string& s) { return Narrow(s); }

struct Env {
    X64CrtEnvEnv env;
    // getenv returns pointers that stay valid until the variable changes: one guest string per name, reused while the value
    // is the same and replaced (the old one is left to its readers, as a stale getenv pointer would be on Windows) otherwise.
    struct Cached { std::string value; uint64_t va = 0; };
    std::map<std::string, Cached> narrow_cache, wide_cache;

    std::vector<std::string>& Table() { return env.table(); }
    auto Find(const std::string& name) {
        const std::string key = Low(name);
        auto& t = Table();
        for (auto it = t.begin(); it != t.end(); ++it) {
            const size_t eq = it->find('=', 1); // a leading '=' is part of the name ("=C:" style entries)
            if (eq != std::string::npos && Low(it->substr(0, eq)) == key) return it;
        }
        return t.end();
    }
    bool Get(const std::string& name, std::string& value) {
        if (name.empty()) return false;
        auto it = Find(name);
        if (it == Table().end()) return false;
        value = it->substr(it->find('=', 1) + 1);
        return true;
    }
    // Sets (value non-null) or removes (nullptr) a variable. false = removing one that does not exist.
    bool Set(const std::string& name, const std::string* value) {
        auto it = Find(name);
        if (!value) {
            if (it == Table().end()) return false;
            Table().erase(it);
            return true;
        }
        if (it == Table().end()) Table().push_back(name + "=" + *value);
        else *it = name + "=" + *value;
        return true;
    }

    uint64_t Invalid(X64HybridExecutor& e, int err, uint64_t ret) {
        env.set_errno(e, err);
        if (env.invalid_parameter) env.invalid_parameter(e);
        return ret;
    }

    template <class S>
    uint64_t GetEnv(X64HybridExecutor& e) {
        using C = typename S::value_type;
        const uint64_t name_va = e.Arg(0);
        if (!name_va) return 0;
        const std::string name = ToNarrow(ReadRaw<S>(e, name_va));
        std::string value;
        if (!Get(name, value)) return 0;
        auto& slot = (sizeof(C) == 1 ? narrow_cache : wide_cache)[Low(name)];
        if (!slot.va || slot.value != value) {
            const S s = FromNarrow<S>(value);
            const uint64_t va = e.HeapAlloc((s.size() + 1) * sizeof(C), true);
            if (!va) return 0;
            e.WriteMem(va, s.data(), s.size() * sizeof(C));
            slot.va = va;
            slot.value = value;
        }
        return slot.va;
    }

    // errno_t getenv_s(size_t* required, char* buf, size_t size, const char* name)
    template <class S>
    uint64_t GetEnvS(X64HybridExecutor& e) {
        using C = typename S::value_type;
        const uint64_t req_va = e.Arg(0), buf = e.Arg(1), size = e.Arg(2), name_va = e.Arg(3);
        if (!req_va || (!buf && size) || (buf && !size)) return Invalid(e, kEInval, kEInval);
        e.WriteU64(req_va, 0);
        if (buf) { const C z = 0; e.WriteMem(buf, &z, sizeof(C)); }
        std::string value;
        if (!name_va || !Get(ToNarrow(ReadRaw<S>(e, name_va)), value)) return 0;
        const S s = FromNarrow<S>(value);
        const uint64_t need = s.size() + 1;
        e.WriteU64(req_va, need);
        if (!buf && !size) return 0;
        if (size < need) return kERange;
        e.WriteMem(buf, s.c_str(), need * sizeof(C));
        return 0;
    }

    // errno_t _dupenv_s(char** buf, size_t* count, const char* name): the buffer comes from the guest malloc.
    template <class S>
    uint64_t DupEnvS(X64HybridExecutor& e) {
        using C = typename S::value_type;
        const uint64_t out_va = e.Arg(0), count_va = e.Arg(1), name_va = e.Arg(2);
        if (!out_va) return Invalid(e, kEInval, kEInval);
        e.WriteU64(out_va, 0);
        if (count_va) e.WriteU64(count_va, 0);
        std::string value;
        if (!name_va || !Get(ToNarrow(ReadRaw<S>(e, name_va)), value)) return 0;
        const S s = FromNarrow<S>(value);
        const uint64_t va = e.HeapAlloc((s.size() + 1) * sizeof(C), true);
        if (!va) { env.set_errno(e, 12); return 12; } // ENOMEM
        e.WriteMem(va, s.c_str(), (s.size() + 1) * sizeof(C));
        e.WriteU64(out_va, va);
        if (count_va) e.WriteU64(count_va, s.size() + 1);
        return 0;
    }

    // int _putenv(const char* "NAME=value"): 0 / -1 (errno). "NAME=" removes the variable.
    template <class S>
    uint64_t PutEnv(X64HybridExecutor& e) {
        const uint64_t va = e.Arg(0);
        if (!va) return Invalid(e, kEInval, ~0ull);
        const std::string kv = ToNarrow(ReadRaw<S>(e, va));
        const size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) return Invalid(e, kEInval, ~0ull);
        const std::string value = kv.substr(eq + 1);
        Set(kv.substr(0, eq), value.empty() ? nullptr : &value); // removing a missing name is not an error for _putenv
        return 0;
    }

    // errno_t _putenv_s(const char* name, const char* value): an empty value removes the variable.
    template <class S>
    uint64_t PutEnvS(X64HybridExecutor& e) {
        const uint64_t name_va = e.Arg(0), value_va = e.Arg(1);
        if (!name_va || !value_va) return Invalid(e, kEInval, kEInval);
        const std::string name = ToNarrow(ReadRaw<S>(e, name_va)), value = ToNarrow(ReadRaw<S>(e, value_va));
        if (name.empty() || name.find('=') != std::string::npos) return Invalid(e, kEInval, kEInval);
        Set(name, value.empty() ? nullptr : &value);
        return 0;
    }

    static void SetLastError(X64HybridExecutor& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastErrorOff, code); }

    // DWORD GetEnvironmentVariableA(name, buf, size): length without the NUL, or the size needed (with it) when too small.
    bool GetVarA(X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t name_va = e.Arg(0), buf = e.Arg(1), size = e.Arg(2) & 0xFFFFFFFFull;
        std::string value;
        if (!name_va || !Get(ReadRaw<std::string>(e, name_va), value)) {
            SetLastError(e, kErrorEnvvarNotFound);
            Ret(cpu, 0);
            return true;
        }
        if (size < value.size() + 1) { Ret(cpu, value.size() + 1); return true; }
        e.WriteMem(buf, value.c_str(), value.size() + 1);
        Ret(cpu, value.size());
        return true;
    }

    // BOOL SetEnvironmentVariable{A,W}(name, value): a NULL value deletes the variable.
    template <class S>
    bool SetVar(X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t name_va = e.Arg(0), value_va = e.Arg(1);
        const std::string name = name_va ? ToNarrow(ReadRaw<S>(e, name_va)) : std::string();
        if (name.empty() || name.find('=') != std::string::npos) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        std::string value;
        if (value_va) value = ToNarrow(ReadRaw<S>(e, value_va));
        if (!Set(name, value_va ? &value : nullptr)) {
            SetLastError(e, kErrorEnvvarNotFound);
            Ret(cpu, 0);
            return true;
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    }
};

} // namespace

void RegisterX64CrtEnvShims(X64HybridExecutor& ex, X64CrtEnvEnv env) {
    auto st = std::make_shared<Env>();
    st->env = std::move(env);
    using A = std::string;
    using W = std::u16string;
    auto reg = [&](const char* name, std::function<uint64_t(Env&, X64HybridExecutor&)> fn) {
        ex.RegisterImport(name, [st, fn](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fn(*st, e)); return true; });
    };
    reg("getenv", [](Env& s, X64HybridExecutor& e) { return s.GetEnv<A>(e); });
    reg("_wgetenv", [](Env& s, X64HybridExecutor& e) { return s.GetEnv<W>(e); });
    reg("getenv_s", [](Env& s, X64HybridExecutor& e) { return s.GetEnvS<A>(e); });
    reg("_wgetenv_s", [](Env& s, X64HybridExecutor& e) { return s.GetEnvS<W>(e); });
    reg("_dupenv_s", [](Env& s, X64HybridExecutor& e) { return s.DupEnvS<A>(e); });
    reg("_wdupenv_s", [](Env& s, X64HybridExecutor& e) { return s.DupEnvS<W>(e); });
    reg("_putenv", [](Env& s, X64HybridExecutor& e) { return s.PutEnv<A>(e); });
    reg("_wputenv", [](Env& s, X64HybridExecutor& e) { return s.PutEnv<W>(e); });
    reg("_putenv_s", [](Env& s, X64HybridExecutor& e) { return s.PutEnvS<A>(e); });
    reg("_wputenv_s", [](Env& s, X64HybridExecutor& e) { return s.PutEnvS<W>(e); });
    // LPCH GetEnvironmentStrings{,A}() / LPWCH GetEnvironmentStringsW(): a copy of the block ("NAME=value\0...\0\0") on the
    // process heap, released by FreeEnvironmentStrings{A,W} (TRUE). Old static CRTs (fmod.dll, bink2w64.dll) build their
    // _environ from it at startup.
    auto env_block = [st](bool wide) {
        return [st, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            std::u16string block;
            for (const std::string& kv : st->Table()) {
                block += Widen(kv);
                block.push_back(0);
            }
            if (block.empty()) block.push_back(0);
            block.push_back(0);
            const size_t unit = wide ? 2 : 1;
            const uint64_t va = e.HeapAlloc(block.size() * unit, false);
            if (!va) { Env::SetLastError(e, 8); Ret(cpu, 0); return true; } // ERROR_NOT_ENOUGH_MEMORY
            if (wide) {
                e.WriteMem(va, block.data(), block.size() * 2);
            } else {
                const std::string a = Narrow(block);
                e.WriteMem(va, a.data(), a.size());
            }
            Ret(cpu, va);
            return true;
        };
    };
    ex.RegisterImport("GetEnvironmentStrings", env_block(false));
    ex.RegisterImport("GetEnvironmentStringsA", env_block(false));
    ex.RegisterImport("GetEnvironmentStringsW", env_block(true));
    auto env_free = [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0)); // kernelbase frees the block with RtlFreeHeap and returns TRUE regardless
        Ret(cpu, 1);
        return true;
    };
    ex.RegisterImport("FreeEnvironmentStringsA", env_free);
    ex.RegisterImport("FreeEnvironmentStringsW", env_free);
    ex.RegisterImport("GetEnvironmentVariableA", [st](X64CpuState& cpu, X64HybridExecutor& e) { return st->GetVarA(cpu, e); });
    ex.RegisterImport("SetEnvironmentVariableA", [st](X64CpuState& cpu, X64HybridExecutor& e) { return st->SetVar<A>(cpu, e); });
    ex.RegisterImport("SetEnvironmentVariableW", [st](X64CpuState& cpu, X64HybridExecutor& e) { return st->SetVar<W>(cpu, e); });
}

} // namespace macky
