#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

namespace macky {

/**
 * imm32.dll (Input Method Manager) for PE32+ guests, on the keyboard layout the rest of the shims model (US, 0x04090409:
 * no IME installed). Registered by RegisterX64CrtAndKernelBaseShims after the user32 window shims (it asks them which HWNDs
 * exist and which thread owns them).
 *
 * Covered imports (all 16 in the IAT of AoMRT_s.exe + the 5 it resolves by name, ImmDisableTextFrameService and ImmLock/Unlock
 * IMC(C), + the rest of the basic family): ImmGetContext, ImmReleaseContext, ImmCreateContext,
 * ImmDestroyContext, ImmAssociateContext, ImmAssociateContextEx, ImmGetDefaultIMEWnd, ImmIsIME, ImmGetOpenStatus,
 * ImmSetOpenStatus, ImmGetConversionStatus, ImmSetConversionStatus, ImmNotifyIME, ImmSetCompositionWindow,
 * ImmGetCompositionWindow, ImmSetCandidateWindow, ImmGetCompositionStringW/A, ImmGetCandidateListW/A, ImmGetIMEFileNameA/W,
 * ImmGetDescriptionW/A, ImmGetVirtualKey, ImmDisableIME, ImmGetProperty, ImmDisableTextFrameService, ImmLockIMC, ImmLockIMCC, ImmUnlockIMC, ImmUnlockIMCC.
 *
 * What is modelled: one default input context (HIMC) per GUI thread, handed out by ImmGetContext to every window of that thread
 * until the guest changes it; contexts of ImmCreateContext; the per-window association (ImmAssociateContext(hwnd, NULL) turns
 * the IME off for that window: ImmGetContext then gives NULL, and the previous HIMC comes back from the call, so a game can
 * restore it); open status, conversion / sentence mode, composition and candidate windows (stored and read back).
 * What is not: there is no IME, so there is never a composition (ImmGetCompositionString and ImmGetCandidateList give 0),
 * ImmNotifyIME has nothing to notify (FALSE), ImmIsIME is FALSE for the US layout (TRUE only for an IME HKL, 0xExxxxxxx) and
 * the file name / description / property of a layout are empty. ImmGetDefaultIMEWnd answers a deterministic per-thread handle
 * (it is not an entry of the window table). ImmDestroyContext of a context still associated reverts those windows to the
 * default one, as Windows does.
 */
void RegisterX64Imm32Shims(X64HybridExecutor& ex);

} // namespace macky
