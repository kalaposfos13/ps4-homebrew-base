#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <orbis/SystemService.h>
#include "logging.h"
#include "types.h"

struct Mcontext {
    u64 mc_onstack;
    u64 mc_rdi;
    u64 mc_rsi;
    u64 mc_rdx;
    u64 mc_rcx;
    u64 mc_r8;
    u64 mc_r9;
    u64 mc_rax;
    u64 mc_rbx;
    u64 mc_rbp;
    u64 mc_r10;
    u64 mc_r11;
    u64 mc_r12;
    u64 mc_r13;
    u64 mc_r14;
    u64 mc_r15;
    int mc_trapno;
    u16 mc_fs;
    u16 mc_gs;
    u64 mc_addr;
    int mc_flags;
    u16 mc_es;
    u16 mc_ds;
    u64 mc_err;
    u64 mc_rip;
    u64 mc_cs;
    u64 mc_rflags;
    u64 mc_rsp;
    u64 mc_ss;
    u64 mc_len;
    u64 mc_fpformat;
    u64 mc_ownedfp;
    u64 mc_lbrfrom;
    u64 mc_lbrto;
    u64 mc_aux1;
    u64 mc_aux2;
    u64 mc_fpstate[104];
    u64 mc_fsbase;
    u64 mc_gsbase;
    u64 mc_spare[6];
};

struct ExStack {
    void* ss_sp;
    std::size_t ss_size;
    int ss_flags;
    int _align;
};

struct Sigset {
    u32 bits[4];
};

union Sigval {
    /* Members as suggested by Annex C of POSIX 1003.1b. */
    int sival_int;
    void* sival_ptr;
    /* 6.0 compatibility */
    int sigval_int;
    void* sigval_ptr;
};

struct Siginfo {
    s32 _si_signo; /* signal number */
    s32 _si_errno; /* errno association */
    /*
     * Cause of signal, one of the SI_ macros or signal-specific
     * values, i.e. one of the FPE_... values for SIGFPE.  This
     * value is equivalent to the second argument to an old-style
     * FreeBSD signal handler.
     */
    s32 _si_code;           /* signal code */
    s32 _si_pid;            /* sending process */
    u32 _si_uid;            /* sender's ruid */
    s32 _si_status;         /* exit value */
    void* _si_addr;         /* faulting instruction */
    union Sigval _si_value; /* signal value */
    union {
        struct {
            s32 _trapno; /* machine specific trap code */
        } _fault;
        struct {
            s32 _timerid;
            s32 _overrun;
        } _timer;
        struct {
            s32 _mqd;
        } _mesgq;
        struct {
            s64 _band; /* band event for SIGPOLL */
        } _poll;       /* was this ever used ? */
        struct {
            s64 __spare1__;
            s32 __spare2__[7];
        } __spare__;
    } _reason;
};

constexpr s32 POSIX_SI_NOINFO = 0;
constexpr s32 POSIX_SI_LWP = 0x10007;

constexpr s32 POSIX_SS_ONSTACK = 0x0001; /* take signal on alternate stack */
constexpr s32 POSIX_SS_DISABLE = 0x0004; /* disable taking signals on alternate stack */

constexpr s32 POSIX_SA_ONSTACK = 0x0001;   /* take signal on signal stack */
constexpr s32 POSIX_SA_RESTART = 0x0002;   /* restart system call on signal return */
constexpr s32 POSIX_SA_RESETHAND = 0x0004; /* reset to SIG_DFL when taking signal */
constexpr s32 POSIX_SA_NODEFER = 0x0010;   /* don't mask the signal we're delivering */
constexpr s32 POSIX_SA_NOCLDWAIT = 0x0020; /* don't keep zombies around */
constexpr s32 POSIX_SA_SIGINFO = 0x0040;   /* signal handler with SA_SIGINFO args */

constexpr s32 POSIX_SIG_BLOCK = 1;   /* block specified signal set */
constexpr s32 POSIX_SIG_UNBLOCK = 2; /* unblock specified signal set */
constexpr s32 POSIX_SIG_SETMASK = 3; /* set specified signal set */

struct Ucontext {
    struct Sigset uc_sigmask;
    int field1_0x10[12];
    Mcontext uc_mcontext;
    Ucontext* uc_link;
    ExStack uc_stack;
    int uc_flags;
    int __spare[4];
    int field7_0x4f4[3];

#ifndef _WIN32
    explicit Ucontext(siginfo_t const* inf, ucontext_t* raw_context);
    ucontext_t* host_context;
#else
    explicit Ucontext(PCONTEXT context);
#endif
    void SyncHostFromGuest();
};

static void LogSigset(const char* name, const sigset_t& set) {
    LOG_INFO("{}: SIGUSR1={} SIGUSR2={} SIGILL={} SIGSEGV={} SIGBUS={}", name,
             sigismember(&set, SIGUSR1), sigismember(&set, SIGUSR2), sigismember(&set, SIGILL),
             sigismember(&set, SIGSEGV), sigismember(&set, SIGBUS));
}

static void LogCurrentSignalMask(const char* name) {
    sigset_t mask{};
    const int ret = pthread_sigmask(POSIX_SIG_SETMASK, nullptr, &mask);

    if (ret != 0) {
        LOG_ERROR("{}: pthread_sigmask query failed: ret={} errno={}", name, ret, errno);
        return;
    }

    LogSigset(name, mask);
}

static void LogPendingSignals(const char* name) {
    sigset_t pending{};

    const int ret = sigpending(&pending);
    if (ret != 0) {
        LOG_ERROR("{}: sigpending failed: ret={} errno={}", name, ret, errno);
        return;
    }

    LogSigset(name, pending);
}

static void LogSigaction(const char* name, int sig, const struct sigaction& action) {
    LOG_INFO("{}: sig={} flags=0x{:x} handler={} sigaction={}", name, sig, action.sa_flags,
             reinterpret_cast<void*>(action.sa_handler),
             reinterpret_cast<void*>(action.sa_sigaction));

    LogSigset((std::string(name) + " mask").c_str(), action.sa_mask);
}

volatile sig_atomic_t g_handler_count = 0;
volatile sig_atomic_t g_last_signal = 0;

sigjmp_buf g_fault_jump;
volatile sig_atomic_t g_fault_expected = 0;

static void PrintResult(const char* name, bool success) {
    if (success)
        LOG_INFO("[PASS] {}", name);
    else
        LOG_ERROR("[FAIL] {}", name);
}

static void SiginfoHandler(int sig, siginfo_t* info, Ucontext* raw_context) {
    ++g_handler_count;
    g_last_signal = sig;

    LOG_INFO("SiginfoHandler: sig={} count={} info={} context={}", sig, g_handler_count,
             static_cast<void*>(info), static_cast<void*>(raw_context));

    // if (info) {
    //     LOG_INFO("SiginfoHandler: si_signo={} si_code={} si_errno={} si_pid={} si_uid={} "
    //              "si_addr={} si_status={}",
    //              info->si_signo, info->si_code, info->si_errno, info->si_pid, info->si_uid,
    //              info->si_addr, info->si_status);
    // }

    if (raw_context) {
        LOG_INFO("SiginfoHandler: guest RIP=0x{:016x} RSP=0x{:016x} RFLAGS=0x{:016x}",
                 raw_context->uc_mcontext.mc_rip, raw_context->uc_mcontext.mc_rsp,
                 raw_context->uc_mcontext.mc_rflags);
    }

    LogCurrentSignalMask("SiginfoHandler mask");

    if (sig == SIGILL) {
        LOG_INFO("SiginfoHandler: advancing RIP from 0x{:016x} to 0x{:016x}",
                 raw_context->uc_mcontext.mc_rip, raw_context->uc_mcontext.mc_rip + 2);
        raw_context->uc_mcontext.mc_rip += 2;
    }

    if (g_fault_expected == sig) {
        LOG_INFO("SiginfoHandler: expected fault {} received, clearing fault state", sig);
        g_fault_expected = 0;
        return;
    }

    LOG_INFO("SiginfoHandler: returning normally");
}

static void SimpleHandler(int sig) {
    ++g_handler_count;
    g_last_signal = sig;

    LOG_INFO("SimpleHandler: sig={} count={} pthread={}", sig, g_handler_count,
             reinterpret_cast<void*>(pthread_self()));

    LogCurrentSignalMask("SimpleHandler mask");
}

static volatile sig_atomic_t g_altstack_handler_called = 0;
static volatile sig_atomic_t g_altstack_onstack = 0;
static volatile sig_atomic_t g_altstack_address_valid = 0;

static std::uintptr_t g_altstack_begin = 0;
static std::uintptr_t g_altstack_end = 0;

static void AltstackHandler(int sig) {
    volatile std::uint8_t stack_marker = 0;

    stack_t current{};
    const bool query_ok = sigaltstack(nullptr, &current) == 0;

    g_altstack_handler_called = sig;
    g_altstack_onstack = query_ok && (current.ss_flags & POSIX_SS_ONSTACK) != 0;

    const auto address = reinterpret_cast<std::uintptr_t>(&stack_marker);
    g_altstack_address_valid = address >= g_altstack_begin && address < g_altstack_end;
}

static bool TestAlternateStackUsage() {
    LOG_INFO("== sigaltstack handler stack usage ==");

    const size_t stack_size = SIGSTKSZ * 2;

    void* stack_memory =
        mmap(nullptr, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (stack_memory == MAP_FAILED) {
        LOG_ERROR("mmap failed: {}", std::strerror(errno));
        return false;
    }

    g_altstack_begin = reinterpret_cast<std::uintptr_t>(stack_memory);
    g_altstack_end = g_altstack_begin + stack_size;

    stack_t stack{};
    stack.ss_sp = stack_memory;
    stack.ss_size = stack_size;
    stack.ss_flags = 0;

    if (sigaltstack(&stack, nullptr) != 0) {
        LOG_ERROR("sigaltstack failed: {}", std::strerror(errno));
        munmap(stack_memory, stack_size);
        return false;
    }

    struct sigaction action{};
    action.sa_sigaction = [](int sig, siginfo_t*, void*) {
        volatile std::uint8_t stack_marker = 0;

        stack_t current{};
        const bool query_ok = sigaltstack(nullptr, &current) == 0;

        g_altstack_handler_called = sig;
        g_altstack_onstack = query_ok && (current.ss_flags & POSIX_SS_ONSTACK) != 0;

        const auto address = reinterpret_cast<std::uintptr_t>(&stack_marker);
        g_altstack_address_valid = address >= g_altstack_begin && address < g_altstack_end;
    };
    action.sa_flags = POSIX_SA_SIGINFO | POSIX_SA_ONSTACK;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGUSR1, &action, nullptr) != 0) {
        LOG_ERROR("sigaction failed: {}", std::strerror(errno));
        stack.ss_flags = POSIX_SS_DISABLE;
        sigaltstack(&stack, nullptr);
        munmap(stack_memory, stack_size);
        return false;
    }

    g_altstack_handler_called = 0;
    g_altstack_onstack = 0;
    g_altstack_address_valid = 0;

    if (raise(SIGUSR1) != 0) {
        LOG_ERROR("raise failed: {}", std::strerror(errno));
        stack.ss_flags = POSIX_SS_DISABLE;
        sigaltstack(&stack, nullptr);
        munmap(stack_memory, stack_size);
        return false;
    }

    stack_t after{};
    const bool query_after_ok = sigaltstack(nullptr, &after) == 0;

    const bool success = g_altstack_handler_called == SIGUSR1 && g_altstack_onstack &&
                         g_altstack_address_valid && query_after_ok &&
                         !(after.ss_flags & POSIX_SS_ONSTACK);

    stack.ss_flags = POSIX_SS_DISABLE;
    if (sigaltstack(&stack, nullptr) != 0) {
        LOG_ERROR("failed to disable alternate stack: {}", std::strerror(errno));
        munmap(stack_memory, stack_size);
        return false;
    }

    munmap(stack_memory, stack_size);

    return success;
}

static bool InstallSiginfoHandler(int sig, int flags = POSIX_SA_SIGINFO) {
    struct sigaction action{};
    struct sigaction old_action{};

    action.sa_sigaction = reinterpret_cast<decltype(action.sa_sigaction)>(SiginfoHandler);
    action.sa_flags = flags;
    sigemptyset(&action.sa_mask);

    LOG_INFO("InstallSiginfoHandler: sig={} flags=0x{:x}", sig, flags);
    LogSigaction("InstallSiginfoHandler new", sig, action);

    errno = 0;
    const int ret = sigaction(sig, &action, &old_action);

    LOG_INFO("InstallSiginfoHandler: sigaction ret={} errno={}", ret, errno);

    if (ret != 0)
        return false;

    LogSigaction("InstallSiginfoHandler old", sig, old_action);
    return true;
}

static bool InstallSimpleHandler(int sig) {
    struct sigaction action{};
    struct sigaction old_action{};

    action.sa_handler = SimpleHandler;
    sigemptyset(&action.sa_mask);

    LOG_INFO("InstallSimpleHandler: sig={}", sig);
    LogSigaction("InstallSimpleHandler new", sig, action);

    errno = 0;
    const int ret = sigaction(sig, &action, &old_action);

    LOG_INFO("InstallSimpleHandler: sigaction ret={} errno={}", ret, errno);

    if (ret != 0)
        return false;

    LogSigaction("InstallSimpleHandler old", sig, old_action);
    return true;
}

static bool TestSigaction() {
    LOG_INFO("== sigaction / SA_SIGINFO ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSiginfoHandler(SIGUSR1))
        return false;

    if (raise(SIGUSR1) != 0)
        return false;

    return g_handler_count == 1 && g_last_signal == SIGUSR1;
}

static bool TestSigactionOldAction() {
    LOG_INFO("== sigaction old action ==");

    if (!InstallSiginfoHandler(SIGUSR1))
        return false;

    struct sigaction action{};
    struct sigaction old_action{};

    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);

    LogSigaction("TestSigactionOldAction installing SIG_IGN", SIGUSR1, action);

    errno = 0;
    const int ret = sigaction(SIGUSR1, &action, &old_action);

    LOG_INFO("sigaction(SIG_IGN): ret={} errno={}", ret, errno);

    if (ret != 0)
        return false;

    LogSigaction("returned old action", SIGUSR1, old_action);

    const bool handler_valid = old_action.sa_handler != nullptr &&
                               old_action.sa_handler != SIG_DFL && old_action.sa_handler != SIG_IGN;

    LOG_INFO("old_action.sa_handler={} valid={}", reinterpret_cast<void*>(old_action.sa_handler),
             handler_valid);

    action.sa_handler = SIG_DFL;

    errno = 0;
    const int restore_ret = sigaction(SIGUSR1, &action, nullptr);

    LOG_INFO("sigaction(SIG_DFL): ret={} errno={}", restore_ret, errno);

    return restore_ret == 0 && handler_valid;
}

static bool TestRaise() {
    LOG_INFO("== raise ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(128))
        return false;

    if (raise(128) != 0)
        return false;

    return g_handler_count == 1 && g_last_signal == 128;
}

static bool TestPthreadKill() {
    LOG_INFO("== pthread_kill ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(SIGUSR2))
        return false;

    const int ret = pthread_kill(pthread_self(), SIGUSR2);

    return ret == 0 && g_handler_count == 1 && g_last_signal == SIGUSR2;
}

static bool TestSignalMask() {
    LOG_INFO("== signal mask / pending ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(SIGUSR1))
        return false;

    sigset_t block{};
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);

    LogSigset("block set", block);
    LogCurrentSignalMask("initial mask");

    errno = 0;
    const int block_ret = pthread_sigmask(POSIX_SIG_BLOCK, &block, nullptr);

    LOG_INFO("pthread_sigmask(POSIX_SIG_BLOCK): ret={} errno={}", block_ret, errno);
    LogCurrentSignalMask("after POSIX_SIG_BLOCK");

    if (block_ret != 0)
        return false;

    LOG_INFO("raising SIGUSR1 while blocked");

    errno = 0;
    const int raise_ret = raise(SIGUSR1);

    LOG_INFO("raise: ret={} errno={} handler_count={} last_signal={}", raise_ret, errno,
             g_handler_count, g_last_signal);

    if (raise_ret != 0)
        return false;

    const bool blocked = g_handler_count == 0;

    LOG_INFO("blocked check: {}", blocked);

    LogPendingSignals("after raise");

    sigset_t pending{};
    if (sigpending(&pending) != 0) {
        LOG_ERROR("sigpending failed: errno={}", errno);
        return false;
    }

    const bool pending_signal = sigismember(&pending, SIGUSR1) == 1;

    LOG_INFO("SIGUSR1 pending: {}", pending_signal);

    errno = 0;
    const int unblock_ret = pthread_sigmask(POSIX_SIG_UNBLOCK, &block, nullptr);

    LOG_INFO("pthread_sigmask(POSIX_SIG_UNBLOCK): ret={} errno={}", unblock_ret, errno);

    LogCurrentSignalMask("after POSIX_SIG_UNBLOCK");
    LogPendingSignals("after POSIX_SIG_UNBLOCK");

    LOG_INFO("final handler_count={} last_signal={}", g_handler_count, g_last_signal);

    return unblock_ret == 0 && blocked && pending_signal && g_handler_count == 1 &&
           g_last_signal == SIGUSR1;
}

static bool TestSigsuspend() {
    LOG_INFO("== sigsuspend ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(SIGUSR1))
        return false;

    sigset_t block{};
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);

    if (pthread_sigmask(POSIX_SIG_BLOCK, &block, nullptr) != 0)
        return false;

    LogCurrentSignalMask("before sigsuspend");

    std::atomic<bool> sender_done = false;

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
        std::atomic<bool>* done;
    } args{pthread_self(), &sender_done};

    auto sender_func_real = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        LOG_INFO("sigsuspend sender: started target={}", reinterpret_cast<void*>(args->target));

        usleep(10000);

        LOG_INFO("sigsuspend sender: sending SIGUSR1");

        const int ret = pthread_kill(args->target, SIGUSR1);

        LOG_INFO("sigsuspend sender: pthread_kill ret={}", ret);

        args->done->store(true);

        LOG_INFO("sigsuspend sender: exiting");
        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func_real, &args) != 0)
        return false;

    sigset_t suspend_mask{};
    sigemptyset(&suspend_mask);

    LogSigset("suspend mask", suspend_mask);

    LOG_INFO("calling sigsuspend");

    errno = 0;
    const int ret = sigsuspend(&suspend_mask);
    const int saved_errno = errno;

    LOG_INFO("sigsuspend returned: ret={} errno={} saved_errno={} handler_count={} last_signal={}",
             ret, errno, saved_errno, g_handler_count, g_last_signal);

    LogCurrentSignalMask("after sigsuspend");
    LogPendingSignals("after sigsuspend");

    pthread_join(sender, nullptr);

    LOG_INFO("sender_done={}", sender_done.load());

    if (pthread_sigmask(POSIX_SIG_UNBLOCK, &block, nullptr) != 0)
        return false;

    LogCurrentSignalMask("after cleanup");

    return ret == -1 && saved_errno == EINTR && sender_done.load() && g_handler_count == 1 &&
           g_last_signal == SIGUSR1;
}

static bool TestSigwait() {
    LOG_INFO("== sigwait ==");

    sigset_t wait_set{};
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGUSR1);

    LogSigset("wait set", wait_set);

    if (pthread_sigmask(POSIX_SIG_BLOCK, &wait_set, nullptr) != 0)
        return false;

    LogCurrentSignalMask("after blocking wait set");
    LogPendingSignals("before sigwait");

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
    } args{pthread_self()};

    auto sender_func = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        LOG_INFO("sigwait sender: sleeping");
        usleep(100000);

        LOG_INFO("sigwait sender: sending SIGUSR1 to target={}",
                 reinterpret_cast<void*>(args->target));

        const int ret = pthread_kill(args->target, SIGUSR1);

        LOG_INFO("sigwait sender: pthread_kill ret={}", ret);

        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func, &args) != 0)
        return false;

    int received = 0;

    LOG_INFO("calling sigwait");

    const int ret = sigwait(&wait_set, &received);

    LOG_INFO("sigwait returned: ret={} received={}", ret, received);

    LogCurrentSignalMask("after sigwait");
    LogPendingSignals("after sigwait");

    pthread_join(sender, nullptr);

    const int unblock_ret = pthread_sigmask(POSIX_SIG_UNBLOCK, &wait_set, nullptr);

    LOG_INFO("unblock after sigwait: ret={}", unblock_ret);
    LogCurrentSignalMask("final mask");

    return ret == 0 && received == SIGUSR1;
}

static bool TestSigwaitMultiple() {
    LOG_INFO("== sigwait with multiple signals ==");

    sigset_t wait_set{};
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGUSR1);
    sigaddset(&wait_set, SIGUSR2);

    LogSigset("wait set", wait_set);

    if (pthread_sigmask(POSIX_SIG_BLOCK, &wait_set, nullptr) != 0)
        return false;

    LogCurrentSignalMask("after blocking wait set");

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
    } args{pthread_self()};

    auto sender_func = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        LOG_INFO("sigwait-multiple sender: sleeping");
        usleep(100000);

        LOG_INFO("sigwait-multiple sender: sending SIGUSR2");

        const int ret = pthread_kill(args->target, SIGUSR2);

        LOG_INFO("sigwait-multiple sender: pthread_kill ret={}", ret);

        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func, &args) != 0)
        return false;

    int received = 0;

    LOG_INFO("calling sigwait with SIGUSR1 + SIGUSR2");

    const int ret = sigwait(&wait_set, &received);

    LOG_INFO("sigwait returned: ret={} received={}", ret, received);

    LogPendingSignals("after sigwait");

    pthread_join(sender, nullptr);

    const int unblock_ret = pthread_sigmask(POSIX_SIG_UNBLOCK, &wait_set, nullptr);

    LOG_INFO("unblock: ret={}", unblock_ret);

    return ret == 0 && received == SIGUSR2;
}

static bool TestAlternateStack() {
    LOG_INFO("== sigaltstack ==");

    size_t stack_size = SIGSTKSZ * 2;

    void* stack_memory =
        mmap(nullptr, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (stack_memory == MAP_FAILED)
        return false;

    stack_t stack{};
    stack.ss_sp = stack_memory;
    stack.ss_size = stack_size;
    stack.ss_flags = 0;

    if (sigaltstack(&stack, nullptr) != 0) {
        munmap(stack_memory, stack_size);
        return false;
    }

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSiginfoHandler(SIGUSR1, SA_SIGINFO | SA_ONSTACK)) {
        munmap(stack_memory, stack_size);
        return false;
    }

    raise(SIGUSR1);

    stack_t current{};
    const bool query_ok = sigaltstack(nullptr, &current) == 0;

    stack.ss_flags = SS_DISABLE;
    sigaltstack(&stack, nullptr);
    munmap(stack_memory, stack_size);

    return query_ok && g_handler_count == 1 && g_last_signal == SIGUSR1;
}

static bool TestHardwareSignal(int sig, const char* name) {
    LOG_INFO("== hardware signal: {} ==", name);

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSiginfoHandler(sig))
        return false;

    g_fault_expected = sig;

    if (sigsetjmp(g_fault_jump, 1) == 0) {
        if (sig == SIGSEGV) {
            volatile std::uint8_t* ptr = nullptr;
            *ptr = 0x42;
        } else if (sig == SIGBUS) {
            /*
             * A truncated mmap-backed file reliably generates SIGBUS.
             */
            const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));

            char path[] = "/tmp/signal-test-XXXXXX";
            const int fd = mkstemp(path);

            if (fd < 0)
                return false;

            unlink(path);

            if (ftruncate(fd, page_size) != 0) {
                close(fd);
                return false;
            }

            void* memory = mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

            if (memory == MAP_FAILED) {
                close(fd);
                return false;
            }

            if (ftruncate(fd, 0) != 0) {
                munmap(memory, page_size);
                close(fd);
                return false;
            }

            volatile std::uint8_t value = static_cast<volatile std::uint8_t*>(memory)[0];

            (void)value;

            munmap(memory, page_size);
            close(fd);
        } else if (sig == SIGILL) {
            asm volatile("ud2");
        }
    }

    const bool recovered = g_fault_expected == 0 && g_handler_count == 1 && g_last_signal == sig;

    return recovered;
}

static bool TestNestedSoftwareSignals() {
    LOG_INFO("== nested software signals ==");

    static volatile sig_atomic_t nested_count = 0;

    struct sigaction action{};
    action.sa_sigaction = [](int sig, siginfo_t*, void*) {
        ++nested_count;

        if (nested_count == 1)
            raise(SIGUSR2);
    };
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGUSR1, &action, nullptr) != 0)
        return false;

    if (InstallSimpleHandler(SIGUSR2) == false)
        return false;

    nested_count = 0;

    if (raise(SIGUSR1) != 0)
        return false;

    return nested_count == 1;
}

static bool TestIgnoredSignal() {
    LOG_INFO("== SIG_IGN ==");

    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGUSR1, &action, nullptr) != 0)
        return false;

    g_handler_count = 0;

    if (raise(SIGUSR1) != 0)
        return false;

    return g_handler_count == 0;
}

static bool TestSignalRestore() {
    LOG_INFO("== handler replacement ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(SIGUSR1))
        return false;

    if (raise(SIGUSR1) != 0)
        return false;

    if (g_handler_count != 1)
        return false;

    if (!InstallSimpleHandler(SIGUSR2))
        return false;

    if (raise(SIGUSR2) != 0)
        return false;

    return g_handler_count == 2 && g_last_signal == SIGUSR2;
}

int main() {
    LOG_INFO("=== Signal subsystem test ===");
    LOG_INFO("PID: {}", getpid());

    int passed = 0;
    int failed = 0;

#define RUN_TEST(test)                                                                             \
    do {                                                                                           \
        if (test) {                                                                                \
            PrintResult(#test, true);                                                              \
            ++passed;                                                                              \
        } else {                                                                                   \
            PrintResult(#test, false);                                                             \
            ++failed;                                                                              \
        }                                                                                          \
    } while (false)

    // RUN_TEST(TestSigaction());
    // RUN_TEST(TestSigactionOldAction());
    // RUN_TEST(TestRaise());
    // RUN_TEST(TestPthreadKill());
    RUN_TEST(TestSignalMask());
    RUN_TEST(TestSigsuspend());
    RUN_TEST(TestSigwait());
    RUN_TEST(TestSigwaitMultiple());
    // RUN_TEST(TestAlternateStack());
    // RUN_TEST(TestNestedSoftwareSignals());
    // RUN_TEST(TestIgnoredSignal());
    // RUN_TEST(TestSignalRestore());
    // RUN_TEST(TestAlternateStack());
    RUN_TEST(TestAlternateStackUsage());
    // // RUN_TEST(TestHardwareSignal(SIGSEGV, "SIGSEGV"));
    // RUN_TEST(TestHardwareSignal(SIGILL, "SIGILL"));

#undef RUN_TEST

    LOG_INFO("=== Results ===");
    LOG_INFO("Passed: {}", passed);
    LOG_INFO("Failed: {}", failed);

    sceSystemServiceLoadExec("exit", nullptr);

    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}