#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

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

static volatile sig_atomic_t g_handler_count = 0;
static volatile sig_atomic_t g_last_signal = 0;

static sigjmp_buf g_fault_jump;
static volatile sig_atomic_t g_fault_expected = 0;

static void PrintResult(const char* name, bool success) {
    if (success)
        LOG_INFO("[PASS] {}", name);
    else
        LOG_ERROR("[FAIL] {}", name);
}

static void SiginfoHandler(int sig, siginfo_t* info, Ucontext* raw_context) {
    ++g_handler_count;
    g_last_signal = sig;

    LOG_INFO("handler: signal={} ({}), code={}, addr={}, context={}", sig, strsignal(sig),
             info ? info->si_code : 0, info ? info->si_addr : nullptr, (void*)raw_context);

    if (sig == SIGILL) {
        raw_context->uc_mcontext.mc_rip += 2;
    }
    if (g_fault_expected == sig) {
        g_fault_expected = 0;
        return;
    }
}

static void SimpleHandler(int sig) {
    ++g_handler_count;
    g_last_signal = sig;

    LOG_INFO("handler: signal={}", sig);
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
    g_altstack_onstack = query_ok && (current.ss_flags & SS_ONSTACK) != 0;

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
        g_altstack_onstack = query_ok && (current.ss_flags & SS_ONSTACK) != 0;

        const auto address = reinterpret_cast<std::uintptr_t>(&stack_marker);
        g_altstack_address_valid = address >= g_altstack_begin && address < g_altstack_end;
    };
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGUSR1, &action, nullptr) != 0) {
        LOG_ERROR("sigaction failed: {}", std::strerror(errno));
        stack.ss_flags = SS_DISABLE;
        sigaltstack(&stack, nullptr);
        munmap(stack_memory, stack_size);
        return false;
    }

    g_altstack_handler_called = 0;
    g_altstack_onstack = 0;
    g_altstack_address_valid = 0;

    if (raise(SIGUSR1) != 0) {
        LOG_ERROR("raise failed: {}", std::strerror(errno));
        stack.ss_flags = SS_DISABLE;
        sigaltstack(&stack, nullptr);
        munmap(stack_memory, stack_size);
        return false;
    }

    stack_t after{};
    const bool query_after_ok = sigaltstack(nullptr, &after) == 0;

    const bool success = g_altstack_handler_called == SIGUSR1 && g_altstack_onstack &&
                         g_altstack_address_valid && query_after_ok &&
                         !(after.ss_flags & SS_ONSTACK);

    stack.ss_flags = SS_DISABLE;
    if (sigaltstack(&stack, nullptr) != 0) {
        LOG_ERROR("failed to disable alternate stack: {}", std::strerror(errno));
        munmap(stack_memory, stack_size);
        return false;
    }

    munmap(stack_memory, stack_size);

    return success;
}

static bool InstallSiginfoHandler(int sig, int flags = SA_SIGINFO) {
    struct sigaction action{};
    action.sa_sigaction = reinterpret_cast<decltype(action.sa_sigaction)>(SiginfoHandler);
    action.sa_flags = flags;
    sigemptyset(&action.sa_mask);

    return sigaction(sig, &action, nullptr) == 0;
}

static bool InstallSimpleHandler(int sig) {
    struct sigaction action{};
    action.sa_handler = SimpleHandler;
    sigemptyset(&action.sa_mask);

    return sigaction(sig, &action, nullptr) == 0;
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

    struct sigaction action{};
    struct sigaction old_action{};

    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGUSR1, &action, &old_action) != 0)
        return false;

    bool initially_valid = old_action.sa_handler != nullptr;

    action.sa_handler = SIG_DFL;
    if (sigaction(SIGUSR1, &action, nullptr) != 0)
        return false;

    return initially_valid;
}

static bool TestRaise() {
    LOG_INFO("== raise ==");

    g_handler_count = 0;
    g_last_signal = 0;

    if (!InstallSimpleHandler(SIGUSR1))
        return false;

    if (raise(SIGUSR1) != 0)
        return false;

    return g_handler_count == 1 && g_last_signal == SIGUSR1;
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

    if (pthread_sigmask(SIG_BLOCK, &block, nullptr) != 0)
        return false;

    if (raise(SIGUSR1) != 0)
        return false;

    bool blocked = g_handler_count == 0;

    sigset_t pending{};
    if (sigpending(&pending) != 0)
        return false;

    bool pending_signal = sigismember(&pending, SIGUSR1) == 1;

    if (pthread_sigmask(SIG_UNBLOCK, &block, nullptr) != 0)
        return false;

    return blocked && pending_signal && g_handler_count == 1 && g_last_signal == SIGUSR1;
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

    if (pthread_sigmask(SIG_BLOCK, &block, nullptr) != 0)
        return false;

    std::atomic<bool> sender_done = false;

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
        std::atomic<bool>* done;
    } args{pthread_self(), &sender_done};

    auto sender_func_real = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        usleep(10000);
        pthread_kill(args->target, SIGUSR1);

        args->done->store(true);
        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func_real, &args) != 0)
        return false;

    sigset_t suspend_mask{};
    sigemptyset(&suspend_mask);

    const int ret = sigsuspend(&suspend_mask);
    const int saved_errno = errno;

    pthread_join(sender, nullptr);

    if (pthread_sigmask(SIG_UNBLOCK, &block, nullptr) != 0)
        return false;

    return ret == -1 && saved_errno == EINTR && sender_done.load() && g_handler_count == 1 &&
           g_last_signal == SIGUSR1;
}

static bool TestSigwait() {
    LOG_INFO("== sigwait ==");

    sigset_t wait_set{};
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGUSR1);

    if (pthread_sigmask(SIG_BLOCK, &wait_set, nullptr) != 0)
        return false;

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
    } args{pthread_self()};

    auto sender_func = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        usleep(100000);
        pthread_kill(args->target, SIGUSR1);

        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func, &args) != 0)
        return false;

    int received = 0;
    const int ret = sigwait(&wait_set, &received);

    pthread_join(sender, nullptr);

    if (pthread_sigmask(SIG_UNBLOCK, &wait_set, nullptr) != 0)
        return false;

    return ret == 0 && received == SIGUSR1;
}

static bool TestSigwaitMultiple() {
    LOG_INFO("== sigwait with multiple signals ==");

    sigset_t wait_set{};
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGUSR1);
    sigaddset(&wait_set, SIGUSR2);

    if (pthread_sigmask(SIG_BLOCK, &wait_set, nullptr) != 0)
        return false;

    pthread_t sender{};

    struct SenderArgs {
        pthread_t target;
    } args{pthread_self()};

    auto sender_func = [](void* raw) -> void* {
        auto* args = static_cast<SenderArgs*>(raw);

        usleep(100000);
        pthread_kill(args->target, SIGUSR2);

        return nullptr;
    };

    if (pthread_create(&sender, nullptr, sender_func, &args) != 0)
        return false;

    int received = 0;
    const int ret = sigwait(&wait_set, &received);

    pthread_join(sender, nullptr);

    if (pthread_sigmask(SIG_UNBLOCK, &wait_set, nullptr) != 0)
        return false;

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

    RUN_TEST(TestSigaction());
    RUN_TEST(TestSigactionOldAction());
    RUN_TEST(TestRaise());
    RUN_TEST(TestPthreadKill());
    RUN_TEST(TestSignalMask());
    RUN_TEST(TestSigsuspend());
    RUN_TEST(TestSigwait());
    RUN_TEST(TestSigwaitMultiple());
    RUN_TEST(TestAlternateStack());
    RUN_TEST(TestNestedSoftwareSignals());
    RUN_TEST(TestIgnoredSignal());
    RUN_TEST(TestSignalRestore());
    RUN_TEST(TestAlternateStack());
    RUN_TEST(TestAlternateStackUsage());
    // RUN_TEST(TestHardwareSignal(SIGSEGV, "SIGSEGV"));
    RUN_TEST(TestHardwareSignal(SIGILL, "SIGILL"));

#undef RUN_TEST

    LOG_INFO("=== Results ===");
    LOG_INFO("Passed: {}", passed);
    LOG_INFO("Failed: {}", failed);

    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}