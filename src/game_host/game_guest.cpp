#include "macky/game_guest.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"
#include "macky/x86_hybrid.hpp"

namespace macky::game {

void X86Guest::PostWindowMessage(uint32_t message, uint32_t wparam, uint32_t lparam) {
    ex_.PostHostWindowEvent(message, wparam, lparam);
}
uint64_t X86Guest::MessagePumpCount() const { return ex_.MessagePumpCount(); }
void X86Guest::RequestStop() { ex_.RequestStop(); }
void X86Guest::SetKeyToggle(uint32_t vk, bool on) { ex_.SetHostKeyToggle(vk, on); }

X64Guest::X64Guest(X64HybridExecutor& ex) : ex_(ex), w_(X64WindowingOf(ex)) {}

X64Windowing* X64Guest::Windowing() const {
    if (!w_) w_ = X64WindowingOf(ex_);
    return w_.get();
}

void X64Guest::PostWindowMessage(uint32_t message, uint32_t wparam, uint32_t lparam) {
    if (auto* w = Windowing()) w->input.Post(message, wparam, lparam);
}
uint64_t X64Guest::MessagePumpCount() const {
    const auto* w = Windowing();
    return w ? w->MessagePumpCount() : 0;
}
void X64Guest::RequestStop() { ex_.RequestStop(); }
void X64Guest::SetKeyToggle(uint32_t vk, bool on) {
    if (auto* w = Windowing()) w->SetKeyToggle(vk, on);
}

} // namespace macky::game
