#pragma once

#include "TestRequire.h"

#include <QtGlobal>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstddef>
#include <iterator>

// Real SQLite errors from a real kernel, for the storage-fault selectors. A
// seccomp filter cannot be removed, which is why each fault is a selector,
// and a process, of its own.
namespace SpoolTests::SyscallFault {

#if defined(__x86_64__)
inline constexpr __u32 kAuditArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
inline constexpr __u32 kAuditArch = AUDIT_ARCH_AARCH64;
#else
#error "CMakeLists.txt builds the storage-fault selectors only for x86_64 and aarch64"
#endif

// From here on the kernel answers every call of syscall number whose byte count (its
// third argument, as for pread64 and pwrite64) exceeds minimumBytes with
// error. Logging and ordinary file reads and writes (read(2), write(2)) carry on.
inline void fail(__u32 number, int error, __u32 minimumBytes)
{
    constexpr auto countLowWord = offsetof(seccomp_data, args) + 2 * sizeof(__u64);
    static_assert(Q_BYTE_ORDER == Q_LITTLE_ENDIAN, "the count's low word is read first");
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kAuditArch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, countLowWord),
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, minimumBytes, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (__u32(error) & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog program { static_cast<unsigned short>(std::size(filter)), filter };
    require(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0, "no_new_privs should be settable");
    require(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) == 0,
        "the fault filter should install");
}

} // namespace SpoolTests::SyscallFault
