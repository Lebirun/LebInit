#include <unistd.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <lebirun.h>
#include <lebirun/syscall.h>
#include <time.h>
#include "log.h"
#include "service.h"

#define COLOR_RESET  "\033[0m"
#define COLOR_CYAN   "\033[36m"
#define COLOR_BOLD   "\033[1m"
#define COLOR_WHITE  "\033[37m"

#define WRITE_LIT(fd, lit) write((fd), (lit), sizeof(lit) - 1)

#define POWER_CMD_SHUTDOWN  0x4321
#define POWER_CMD_REBOOT    0x1234

enum {
    POWER_NONE,
    POWER_SOFT_REBOOT,
    POWER_REBOOT,
    POWER_SHUTDOWN
};

static volatile sig_atomic_t g_power_action;
static volatile sig_atomic_t g_child_event;
static sigset_t power_signals;
static sigset_t wake_signals;

static void handle_power(int sig)
{
    if (sig == SIGUSR1)
        g_power_action = POWER_SHUTDOWN;
    else if (sig == SIGUSR2 && g_power_action < POWER_REBOOT)
        g_power_action = POWER_REBOOT;
    else if (sig == SIGTERM && g_power_action == POWER_NONE)
        g_power_action = POWER_SOFT_REBOOT;
}

static void handle_sigchld(int sig)
{
    (void)sig;
    g_child_event = 1;
}

static void setup_signals(void)
{
    struct sigaction sa = { 0 };

    sa.sa_handler = handle_power;
    sigemptyset(&power_signals);
    sigaddset(&power_signals, SIGUSR1);
    sigaddset(&power_signals, SIGUSR2);
    sigaddset(&power_signals, SIGTERM);
    wake_signals = power_signals;
    sigaddset(&wake_signals, SIGCHLD);
    sa.sa_mask = power_signals;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    sa.sa_handler = handle_sigchld;
    sa.sa_flags = SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
}

static void wait_for_service_event(time_t delay)
{
    struct timespec timeout = { 0, 0 };
    sigset_t old_mask;
    int result;

    if (delay == 0)
        return;
    if (sigprocmask(SIG_BLOCK, &wake_signals, &old_mask) < 0) {
        sleep(1);
        return;
    }
    if (delay > 0) {
        timeout.tv_sec = delay / 1000;
        timeout.tv_nsec = delay % 1000 * 1000000;
    }
    result = 0;
    if (g_power_action == POWER_NONE && !g_child_event)
        result = pselect(0, NULL, NULL, NULL, delay < 0 ? NULL : &timeout, &old_mask);
    result = result < 0 && errno != EINTR;
    sigprocmask(SIG_SETMASK, &old_mask, NULL);
    if (result)
        sleep(1);
}

static void kill_all_children(void)
{
    struct timespec delay = { 0, 50000000 };
    int sig;
    int wpid;
    int i;

    sig = SIGTERM;
    for (;;) {
        kill(-1, sig);
        for (i = 0; i < 20; i++) {
            do {
                wpid = waitpid(-1, NULL, WNOHANG);
            } while (wpid > 0 || (wpid < 0 && errno == EINTR));
            if (wpid < 0)
                break;
            nanosleep(&delay, NULL);
        }
        if (sig == SIGKILL)
            break;
        sig = SIGKILL;
    }
}

static void do_shutdown(void)
{
    log_info("System is shutting down...");
    kill_all_children();
    log_info("Powering off");
    leb_syscall1(LEB_SYSCALL_REBOOT, POWER_CMD_SHUTDOWN);
    for (;;)
        sleep(1);
}

static void do_reboot(void)
{
    log_info("System is rebooting...");
    kill_all_children();
    log_info("Rebooting now");
    leb_syscall1(LEB_SYSCALL_REBOOT, POWER_CMD_REBOOT);
    for (;;)
        sleep(1);
}

static void print_banner(void)
{
    write(1, "\n", 1);
    WRITE_LIT(1, COLOR_BOLD COLOR_CYAN);
    WRITE_LIT(1, "  _          _     _____       _ _   \n");
    WRITE_LIT(1, " | |        | |   |_   _|     (_) |  \n");
    WRITE_LIT(1, " | |     ___| |__   | |  _ __  _| |_ \n");
    WRITE_LIT(1, " | |    / _ \\ '_ \\  | | | '_ \\| | __|\n");
    WRITE_LIT(1, " | |___|  __/ |_) |_| |_| | | | | |_ \n");
    WRITE_LIT(1, " |______\\___|_.__/|_____|_| |_|_|\\__|\n");
    WRITE_LIT(1, COLOR_RESET);
    write(1, "\n", 1);
    WRITE_LIT(1, COLOR_WHITE " Lebirun Init System" COLOR_RESET "\n\n");
}

int __attribute__((section(".text.hot.user"))) main(void)
{
    lservice_t *services;
    int num_svcs;
    int status;
    int wpid;
    char *argv[2];
    char *envp[1];
    int invalid;
    sig_atomic_t action;
    sigset_t old_mask;
    time_t delay;

    if (getpid() != 1) {
        WRITE_LIT(2, "LebInit: init is already running (PID 1)\n");
        return 1;
    }

    setup_signals();
    print_banner();

    log_info("LebInit starting as PID 1");

    for (;;) {
        num_svcs = services_load(&services, &invalid);
        if (num_svcs < 0)
            log_fail("Could not load service configuration");
        if (num_svcs > 0) {
            log_info("Starting services...");
            services_start_all(services, num_svcs, &g_power_action);
        }

        while (g_power_action == POWER_NONE) {
            g_child_event = 0;
            do {
                wpid = waitpid(-1, &status, WNOHANG);
                if (wpid > 0)
                    services_reap(services, num_svcs, wpid, status);
            } while (g_power_action == POWER_NONE &&
                     (wpid > 0 || (wpid < 0 && errno == EINTR)));
            if (g_power_action == POWER_NONE) {
                delay = services_update(services, num_svcs);
                wait_for_service_event(delay);
            }
        }

        services_stop_all(services, num_svcs);
        services_free(services);
        sigprocmask(SIG_BLOCK, &power_signals, &old_mask);
        action = g_power_action;
        g_power_action = POWER_NONE;
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        if (action == POWER_SHUTDOWN)
            do_shutdown();
        if (action == POWER_REBOOT)
            do_reboot();

        log_info("Soft-reboot: restarting userspace...");
        kill_all_children();
        if (g_power_action == POWER_SHUTDOWN)
            do_shutdown();
        if (g_power_action == POWER_REBOOT)
            do_reboot();
        log_ok("Userspace stopped, restarting init");
        argv[0] = "/init";
        argv[1] = NULL;
        envp[0] = NULL;
        execve("/init", argv, envp);
        log_warn("execve failed, falling back to service respawn");
    }
}
