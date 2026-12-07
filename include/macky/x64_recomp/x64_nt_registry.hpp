#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

/**
 * Direct NT registry system calls of the PE32+ guest, over the one emulated registry
 * (macky/win32_registry.hpp): NtOpenKey, NtOpenKeyEx, NtCreateKey, NtQueryValueKey,
 * NtEnumerateKey, NtEnumerateValueKey, NtQueryKey.
 *
 * A key handle IS the registry's own handle (2 mod 4, from 0x1002): the RegXxx shims accept the
 * handle an NtOpenKey returned and the other way round, as on Windows. Kernel-object handles of
 * x64_shims_crt.cpp are multiples of 4, so the two tables never collide.
 *
 * Paths: \Registry\Machine\... is HKLM; \Registry\User\S-1-5-21-0-0-0-1000\... (the one local
 * user) is HKCU; \Registry\User\.Default\... and any other \Registry\User\<name>\... is HKU; a
 * relative name opens under RootDirectory, a key handle. Not modelled: NtSetValueKey,
 * NtDeleteKey and friends (the guest only reads and creates keys here), key notifications.
 * Key last-write times are one fixed instant. Closing is NtClose / CloseHandle / RegCloseKey.
 */
void RegisterX64NtRegistrySyscalls(X64HybridExecutor& ex);

// NtClose / CloseHandle on a handle that is not a kernel object: closes it if it is an open
// registry key. False when it is not a key handle either (STATUS_INVALID_HANDLE).
bool X64CloseRegistryKeyHandle(uint64_t handle);

} // namespace macky
