// Tests del shim de credenciales Win32 (CredWriteW / CredReadW / CredEnumerateW / CredDeleteW / CredFree).
// Compilar con -UNDEBUG.

#undef NDEBUG
#include "macky/win32_shims/win32_cred.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace macky::win32_cred;

namespace {

CredentialRecord Make(const std::u16string& target, std::vector<uint8_t> blob,
                      uint32_t persist = CRED_PERSIST_LOCAL_MACHINE) {
    CredentialRecord r;
    r.type = CRED_TYPE_GENERIC;
    r.target_name = target;
    r.user_name = u"player@example";
    r.comment = u"XAL";
    r.persist = persist;
    r.credential_blob = std::move(blob);
    return r;
}

bool FileExists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}

void TestWriteReadDelete() {
    CredentialStore store;
    assert(store.CredWriteW(Make(u"Xbl|DeviceKey", {1, 2, 3}), 0));
    assert(LastError() == ERROR_SUCCESS);

    CredentialRecord* rec = nullptr;
    assert(store.CredReadW(u"XBL|DEVICEKEY", CRED_TYPE_GENERIC, 0, &rec));  // insensible a mayúsculas
    assert(rec != nullptr);
    assert(rec->target_name == u"Xbl|DeviceKey");
    assert(rec->target_name_utf8() == "Xbl|DeviceKey");
    assert((rec->credential_blob == std::vector<uint8_t>{1, 2, 3}));
    assert(rec->last_written > 116444736000000000ull);
    assert(store.OutstandingBuffers() == 1);
    store.CredFree(rec);
    assert(store.OutstandingBuffers() == 0);
    store.CredFree(nullptr);

    // Reescribir reemplaza (misma clave TargetName+Type, sin distinguir mayúsculas).
    assert(store.CredWriteW(Make(u"xbl|devicekey", {9}), 0));
    assert(store.Snapshot().size() == 1);

    // CRED_PRESERVE_CREDENTIAL_BLOB conserva el blob anterior.
    auto upd = Make(u"Xbl|DeviceKey", {});
    upd.comment = u"nuevo";
    assert(store.CredWriteW(upd, CRED_PRESERVE_CREDENTIAL_BLOB));
    assert(store.CredReadW(u"Xbl|DeviceKey", CRED_TYPE_GENERIC, 0, &rec));
    assert((rec->credential_blob == std::vector<uint8_t>{9}) && rec->comment == u"nuevo");
    store.CredFree(rec);

    // Otro tipo no colisiona.
    assert(!store.CredReadW(u"Xbl|DeviceKey", CRED_TYPE_DOMAIN_PASSWORD, 0, &rec));
    assert(LastError() == ERROR_NOT_FOUND && rec == nullptr);

    assert(store.CredDeleteW(u"XBL|devicekey", CRED_TYPE_GENERIC, 0));
    assert(!store.CredReadW(u"Xbl|DeviceKey", CRED_TYPE_GENERIC, 0, &rec));
    assert(LastError() == ERROR_NOT_FOUND);
    assert(!store.CredDeleteW(u"Xbl|DeviceKey", CRED_TYPE_GENERIC, 0));
    assert(LastError() == ERROR_NOT_FOUND);

    // Parámetros inválidos.
    assert(!store.CredWriteW(Make(u"", {1}), 0));
    assert(LastError() == ERROR_INVALID_PARAMETER);
    assert(!store.CredWriteW(Make(u"x", std::vector<uint8_t>(CRED_MAX_CREDENTIAL_BLOB_SIZE + 1)), 0));
    assert(LastError() == ERROR_INVALID_PARAMETER);
    assert(!store.CredWriteW(Make(u"x", {1}), 0x80));
    assert(LastError() == ERROR_INVALID_FLAGS);
    assert(!store.CredReadW(nullptr, CRED_TYPE_GENERIC, 0, &rec));
    assert(LastError() == ERROR_INVALID_PARAMETER);
    std::puts("ok  write/read/delete/not-found");
}

void TestEnumerate() {
    CredentialStore store;
    assert(store.CredWriteW(Make(u"xbl|devicekey_123", {0xAA}), 0));
    assert(store.CredWriteW(Make(u"Xbl|DeviceKey_456", {0xBB}), 0));
    assert(store.CredWriteW(Make(u"Steam|Token", {0xCC}), 0));

    uint32_t count = 0;
    CredentialRecord** creds = nullptr;

    // nullptr y vacío: todas.
    assert(store.CredEnumerateW(nullptr, 0, &count, &creds) && count == 3 && creds[3] == nullptr);
    store.CredFree(creds);
    assert(store.CredEnumerateW(u"", 0, &count, &creds) && count == 3);
    store.CredFree(creds);
    assert(store.CredEnumerateW(nullptr, CRED_ENUMERATE_ALL_CREDENTIALS, &count, &creds) && count == 3);
    store.CredFree(creds);
    assert(!store.CredEnumerateW(u"x*", CRED_ENUMERATE_ALL_CREDENTIALS, &count, &creds));
    assert(LastError() == ERROR_INVALID_FLAGS);

    // Exacto, insensible a mayúsculas.
    assert(store.CredEnumerateW(u"STEAM|token", 0, &count, &creds) && count == 1);
    assert(creds[0]->target_name == u"Steam|Token");
    store.CredFree(creds);
    assert(!store.CredEnumerateW(u"Steam|Tok", 0, &count, &creds));  // exacto no es prefijo
    assert(LastError() == ERROR_NOT_FOUND && count == 0 && creds == nullptr);

    // Prefijo*, insensible a mayúsculas (caso XAL).
    assert(store.CredEnumerateW(u"Xbl|DeviceKey*", 0, &count, &creds));
    assert(count == 2);
    bool saw123 = false, saw456 = false;
    for (uint32_t i = 0; i < count; ++i) {
        assert(creds[i]->target_name != u"Steam|Token");
        if (creds[i]->target_name == u"xbl|devicekey_123") saw123 = creds[i]->credential_blob[0] == 0xAA;
        if (creds[i]->target_name == u"Xbl|DeviceKey_456") saw456 = creds[i]->credential_blob[0] == 0xBB;
    }
    assert(saw123 && saw456);
    store.CredFree(creds);
    assert(store.CredEnumerateW(u"*", 0, &count, &creds) && count == 3);
    store.CredFree(creds);

    // Sin coincidencias -> ERROR_NOT_FOUND.
    assert(!store.CredEnumerateW(u"Nada|*", 0, &count, &creds));
    assert(LastError() == ERROR_NOT_FOUND && count == 0 && creds == nullptr);
    assert(store.OutstandingBuffers() == 0);

    // Helper directo.
    assert(TargetMatchesFilter(u"ÁBC", u"ábc"));
    assert(!TargetMatchesFilter(u"ab", u"abc*"));
    std::puts("ok  enumerate (null, exacto, prefijo*, not-found)");
}

void TestPersistence() {
    char dir_tmpl[] = "/tmp/macky_cred_XXXXXX";
    const char* dir = ::mkdtemp(dir_tmpl);
    assert(dir != nullptr);
    const std::string path = std::string(dir) + "/credentials.bin";
    const std::vector<uint8_t> key_blob = {0x00, 0xFF, 0x10, 0x7F, 0x80, 0x01};

    {
        CredentialStore store(path);
        assert(store.Snapshot().empty());
        assert(store.CredWriteW(Make(u"Xbl|DeviceKey_ñ€😀", key_blob), 0));
        assert(FileExists(path) && !FileExists(path + ".tmp"));
        assert(store.CredWriteW(Make(u"Steam|Token", {7, 7}), 0));
        assert(FileExists(path + ".bak"));  // la versión anterior queda como .bak
        assert(store.CredWriteW(Make(u"Session|Only", {5}, CRED_PERSIST_SESSION), 0));
    }

    struct stat st {};
    assert(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    assert(::stat((path + ".bak").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

    {
        CredentialStore store(path);
        assert(store.Snapshot().size() == 2);  // la de sesión no se persiste
        uint32_t count = 0;
        CredentialRecord** creds = nullptr;
        assert(store.CredEnumerateW(u"XBL|DEVICEKEY*", 0, &count, &creds) && count == 1);
        assert(creds[0]->target_name == u"Xbl|DeviceKey_ñ€😀");
        assert(creds[0]->target_name_utf8() == "Xbl|DeviceKey_ñ€😀");
        assert(creds[0]->credential_blob == key_blob);
        assert(creds[0]->user_name == u"player@example" && creds[0]->comment == u"XAL");
        assert(creds[0]->persist == CRED_PERSIST_LOCAL_MACHINE);
        store.CredFree(creds);
        assert(store.CredDeleteW(u"steam|token", CRED_TYPE_GENERIC, 0));
    }
    {
        CredentialStore store(path);
        assert(store.Snapshot().size() == 1);
    }

    // Archivo principal corrupto -> se recupera del .bak.
    {
        FILE* f = std::fopen(path.c_str(), "wb");
        assert(f);
        std::fputs("basura", f);
        std::fclose(f);
        CredentialStore store(path);
        assert(store.Snapshot().size() == 2);  // .bak tenía Xbl + Steam
    }

    ::unlink(path.c_str());
    ::unlink((path + ".bak").c_str());
    ::rmdir(dir);
    std::puts("ok  persistencia atómica (.tmp/.bak, 0600, recarga, recuperación)");
}

void TestUtf() {
    assert(Utf16ToUtf8(Utf8ToUtf16("a€😀")) == "a€😀");
    assert(Utf8ToUtf16("\xFF") == u"�");
    std::puts("ok  utf");
}

}  // namespace

int main() {
    TestWriteReadDelete();
    TestEnumerate();
    TestPersistence();
    TestUtf();
    std::puts("test_win32_cred: todo OK");
    return 0;
}
