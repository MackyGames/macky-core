#pragma once

// UCRT api-ms-win-crt-environment-l1-1-0 for PE32+ guests (x64_shims_crt_env.cpp): getenv / _wgetenv, getenv_s / _wgetenv_s,
// _dupenv_s / _wdupenv_s, _putenv[_s] / _wputenv[_s], plus the kernel32 pair that shares the same table
// (GetEnvironmentVariableA, SetEnvironmentVariableA / W). GetEnvironmentVariableW lives in x64_shims_crt.cpp and reads the
// same "NAME=value" list. Names are case-insensitive, as on Windows.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <functional>
#include <string>
#include <vector>

namespace macky {

struct X64CrtEnvEnv {
    std::function<std::vector<std::string>&()> table;            // the guest's "NAME=value" list (X64CrtShimConfig::environment)
    std::function<void(X64HybridExecutor&, int)> set_errno;      // errno of the calling thread
    std::function<void(X64HybridExecutor&)> invalid_parameter;   // _set_invalid_parameter_handler routine, when one is set
};

void RegisterX64CrtEnvShims(X64HybridExecutor& ex, X64CrtEnvEnv env);

} // namespace macky
