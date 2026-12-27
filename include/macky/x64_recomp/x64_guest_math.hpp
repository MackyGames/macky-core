#pragma once
// The game's own C maths. Windows' ucrtbase.dll and macOS' libm answer the same sinf, powf or tan with a different last bit
// in 0.2 % to 38 % of the calls (measured with the 10.0.18362 DLL). A game that keeps its players in step by running the
// same simulation on every machine drifts apart on that, so the functions that differ run from the ucrtbase.dll that ships
// with the game; floor, sqrt, fmod and the like are exact on both and stay with the host.
#include <string>

namespace macky {

class X64HybridExecutor;

// Loads `ucrtbase_path` out of the guest's sight, runs its DllMain and points the program's maths imports at it. Call it once
// the import handlers are registered and before the program's entry point. Returns how many functions were bound, 0 with
// `error` set when the DLL could not be used (the imports then keep the host's libm).
int LoadX64GuestMath(X64HybridExecutor& ex, const std::string& ucrtbase_path, std::string& error);

} // namespace macky
