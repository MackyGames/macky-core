#pragma once

// UCRT api-ms-win-crt-runtime-l1-1-0 error-message family for PE32+ guests (x64_shims_crt_errmsg.cpp): strerror, strerror_s,
// _strerror, _strerror_s, _wcserror, _wcserror_s, __wcserror, __wcserror_s, __sys_nerr, __sys_errlist, plus the errno
// accessors _get_errno, _get_doserrno, _set_doserrno, __doserrno. The messages are the UCRT's own English table
// (errno 0..42; anything else is "Unknown error", as _sys_nerr = 43).

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <functional>
#include <string>

namespace macky {

struct X64CrtErrEnv {
    std::function<uint64_t(X64HybridExecutor&)> errno_va;       // guest address of the calling thread's errno
    std::function<uint64_t(X64HybridExecutor&)> doserrno_va;    // guest address of _doserrno
    std::function<void(X64HybridExecutor&)> invalid_parameter;  // _set_invalid_parameter_handler routine, when one is set
};

// The UCRT message for `errnum` (out of range -> "Unknown error"). Exposed for tests.
const char* X64CrtErrorMessage(int errnum);
constexpr int kX64CrtSysNerr = 43;

void RegisterX64CrtErrorShims(X64HybridExecutor& ex, X64CrtErrEnv env);

} // namespace macky
