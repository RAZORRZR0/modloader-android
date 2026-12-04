// Android replacement for upstream exception.cpp: log fatal signals to modloader.log, then chain to the previous handler.
#include <windows.h>
#include <csignal>
#include <cinttypes>

static void (*g_cb)(const char*);
static struct sigaction g_old[32];
static const int kSignals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };

static void OnSignal(int sig, siginfo_t* info, void* ctx)
{
    char buf[512];
    Dl_info di{};
    void* pc = ctx ? (void*)((ucontext_t*)ctx)->uc_mcontext.pc : nullptr;
    dladdr(pc, &di);
    snprintf(buf, sizeof(buf),
             "Unhandled signal %d (%s) at fault address %p\npc %p = %s+0x%" PRIxPTR " (%s)\n",
             sig, strsignal(sig), info ? info->si_addr : nullptr, pc,
             di.dli_fname ? di.dli_fname : "?", (uintptr_t)pc - (uintptr_t)di.dli_fbase,
             di.dli_sname ? di.dli_sname : "?");
    if (g_cb) { auto cb = g_cb; g_cb = nullptr; cb(buf); }   // once: the callback shuts the loader down

    // Chain to the previous handler (game's own crash reporter / debuggerd).
    const struct sigaction& old = g_old[sig];
    if (old.sa_flags & SA_SIGINFO) { if (old.sa_sigaction) return old.sa_sigaction(sig, info, ctx); }
    else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) return old.sa_handler(sig);
    signal(sig, SIG_DFL);
    raise(sig);
}

int InstallExceptionCatcher(void (*cb)(const char* buffer))
{
    g_cb = cb;
    struct sigaction sa{};
    sa.sa_sigaction = OnSignal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int s : kSignals) sigaction(s, &sa, &g_old[s]);
    return 1;
}
