#pragma once

namespace macky {

class X64HybridExecutor;

/**
 * msvcp140.dll PPL task runtime for PE32+ guests (x64_shims_msvcp140_ppl.cpp): the exports <ppltasks.h> and std::async
 * call in a desktop (non-_CRT_APP) build, following microsoft/STL stl/src/ppltasks.cpp and taskscheduler.cpp:
 *
 *   task_continuation_context()        _ContextCallback(false) + _M_RunInline(false): 16 zero bytes (+0 context, +8 bool).
 *   _ContextCallback::_Capture/_Reset/_Assign   no-ops; _IsCurrentOriginSTA false; _Task_impl_base::_IsNonBlockingThread false.
 *   _ContextCallback::_CallInContext(std::function<void()> by value, bool)   calls it, then destroys the by-value argument
 *                                      (MSVC: the callee destroys parameters). std::function x64: 64 bytes, _Impl* at +56;
 *                                      _Func_base vtable: 2 _Do_call, 4 _Delete_this(bool dealloc = impl not local).
 *   _TaskEventLogger::_Log*            no-ops (desktop msvcp140 logs nothing).
 *   _Schedule_chore / _Reschedule_chore / _Release_chore   _Threadpool_chore { +0 _M_work, +8 _M_callback, +16 _M_data } on
 *                                      the kernel32 threadpool shims (CreateThreadpoolWork / Submit / Close); the work callback is
 *                                      a host trampoline that runs _M_callback(_M_data). msvcp140 is a DLL (CRTDLL2), so no
 *                                      outstanding-task counting.
 *   _ReportUnobservedException / _ExceptionHolder::ReportUnhandledError   __fastfail(FAST_FAIL_INVALID_ARG): the process ends
 *                                      with STATUS_STACK_BUFFER_OVERRUN (0xC0000409).
 *   platform::GetCurrentThreadId       ::GetCurrentThreadId().
 */
void RegisterX64Msvcp140PplShims(X64HybridExecutor& ex);

} // namespace macky
