#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <lebirun.h>
#include "../about.h"
#include "../log.h"
#include "../service.h"

#define WRITE_LIT(fd, lit) write((fd), (lit), sizeof(lit) - 1)

static void usage(int fd)
{
    WRITE_LIT(fd, "Usage: lebinit <command>\n");
    WRITE_LIT(fd, "  list [--names]   List configured services in startup order\n");
    WRITE_LIT(fd, "  show NAME        Show one service's settings\n");
    WRITE_LIT(fd, "  is-enabled NAME  Report whether a service is enabled at boot\n");
    WRITE_LIT(fd, "  check [FILE...]  Check files or installed .lservice configuration\n");
    WRITE_LIT(fd, "  version          Show the LebInit version\n");
    WRITE_LIT(fd, "  shutdown         Power off the system\n");
    WRITE_LIT(fd, "  reboot           Reboot the system\n");
    WRITE_LIT(fd, "  soft-reboot      Restart userspace only\n");
    WRITE_LIT(fd, "  help             Show this help\n");
}

static const char *service_type(const lservice_t *svc)
{
    if (svc->type == SVC_TYPE_ONESHOT)
        return "oneshot";
    if (svc->type == SVC_TYPE_FORKING)
        return "forking";
    return "daemon";
}

static const char *restart_policy(const lservice_t *svc)
{
    if (svc->restart == SVC_RESTART_ALWAYS)
        return "always";
    if (svc->restart == SVC_RESTART_ONFAIL)
        return "on-failure";
    return "no";
}

static const char *instance_mode(const lservice_t *svc)
{
    return svc->instances == SVC_INSTANCES_AUTO ? "auto" : "single";
}

static void show_setting(const char *key, const char *value)
{
    write(1, key, strlen(key));
    WRITE_LIT(1, "=");
    write(1, value, strlen(value));
    WRITE_LIT(1, "\n");
}

static void show_number(const char *key, int value)
{
    write(1, key, strlen(key));
    WRITE_LIT(1, "=");
    write_number(1, value);
    WRITE_LIT(1, "\n");
}

static void show_service(const lservice_t *svc)
{
    show_setting("Name", svc->name);
    show_setting("Enabled", svc->enabled ? "yes" : "no");
    if (*svc->description)
        show_setting("Description", svc->description);
    show_setting("Silent", svc->silent ? "yes" : "no");
    if (*svc->start_msg)
        show_setting("StartMsg", svc->start_msg);
    if (*svc->ok_msg)
        show_setting("OkMsg", svc->ok_msg);
    show_setting("Type", service_type(svc));
    show_setting("Start", svc->exec_start);
    if (*svc->exec_stop) {
        show_setting("Stop", svc->exec_stop);
        show_number("StopTimeout", svc->stop_timeout);
    }
    if (*svc->working_directory)
        show_setting("WorkingDirectory", svc->working_directory);
    show_setting("Instances", instance_mode(svc));
    if (svc->instances == SVC_INSTANCES_AUTO)
        show_number("ConsoleCount", svc->instance_count);
    else if (svc->console >= 0)
        show_number("Console", svc->console);
    if (svc->type == SVC_TYPE_ONESHOT && svc->instances == SVC_INSTANCES_NONE)
        show_number("StartTimeout", svc->start_timeout);
    show_setting("Restart", restart_policy(svc));
    if (svc->restart != SVC_RESTART_NO)
        show_number("RestartDelay", svc->restart_delay);
    if (*svc->after)
        show_setting("After", svc->after);
    if (*svc->before)
        show_setting("Before", svc->before);
}

static void print_column(const char *value, size_t width)
{
    static const char spaces[] = "                ";
    size_t length;
    size_t padding;
    size_t chunk;

    length = strlen(value);
    write(1, value, length);
    if (length >= width)
        return;
    padding = width - length;
    while (padding) {
        chunk = padding < sizeof(spaces) - 1 ? padding : sizeof(spaces) - 1;
        write(1, spaces, chunk);
        padding -= chunk;
    }
}

static void list_services(lservice_t *svcs, int count, int names_only)
{
    const lservice_t *svc;
    size_t name_width;
    size_t length;
    int i;

    name_width = sizeof("NAME") - 1;
    if (!names_only && count) {
        for (i = 0; i < count; i++) {
            length = strlen(svcs[i].name);
            if (length > name_width)
                name_width = length;
        }
        name_width += 2;
        print_column("NAME", name_width);
        WRITE_LIT(1, "ENABLED  TYPE     RESTART     INSTANCES  DESCRIPTION\n");
    }

    for (i = 0; i < count; i++) {
        svc = &svcs[svcs[0].start_order[i]];
        if (names_only) {
            write(1, svc->name, strlen(svc->name));
        } else {
            print_column(svc->name, name_width);
            print_column(svc->enabled ? "yes" : "no", 9);
            print_column(service_type(svc), 9);
            print_column(restart_policy(svc), 12);
            print_column(instance_mode(svc), 11);
            write(1, svc->description, strlen(svc->description));
        }
        WRITE_LIT(1, "\n");
    }
}

static int read_services(const char *command, const char *name, int names_only)
{
    lservice_t *svcs;
    int count;
    int invalid;
    int i;

    count = services_load(&svcs, &invalid);
    if (count < 0) {
        WRITE_LIT(2, "lebinit: could not load " SERVICES_DIR "\n");
        return 1;
    }

    if (strcmp(command, "list") == 0) {
        if (count || names_only)
            list_services(svcs, count, names_only);
        else if (!invalid)
            WRITE_LIT(1, "No services configured in " SERVICES_DIR ".\n");
    } else if (name) {
        for (i = 0; i < count; i++) {
            if (strcmp(svcs[i].name, name) == 0)
                break;
        }
        if (i < count) {
            invalid = 0;
            if (strcmp(command, "show") == 0) {
                show_service(&svcs[i]);
            } else if (svcs[i].enabled) {
                WRITE_LIT(1, "enabled\n");
            } else {
                WRITE_LIT(1, "disabled\n");
                invalid = 1;
            }
        } else {
            WRITE_LIT(2, "lebinit: unknown service ");
            write(2, name, strlen(name));
            WRITE_LIT(2, "\n");
            invalid = 1;
        }
    } else if (!invalid) {
        if (!count) {
            WRITE_LIT(2, "lebinit: no .lservice files found in " SERVICES_DIR "\n");
            invalid = 1;
        } else {
            WRITE_LIT(1, "Validated ");
            write_number(1, count);
            if (count == 1)
                WRITE_LIT(1, " .lservice file in " SERVICES_DIR ".\n");
            else
                WRITE_LIT(1, " .lservice files in " SERVICES_DIR ".\n");
        }
    }

    services_free(svcs);
    return invalid;
}

int main(int argc, char **argv)
{
    const char *cmd;
    int sig;
    int invalid;
    int i;

    if (argc < 2) {
        usage(2);
        return 1;
    }

    cmd = argv[1];
    if (strcmp(cmd, "check") == 0) {
        if (argc == 2)
            return read_services(cmd, NULL, 0);
        invalid = 0;
        for (i = 2; i < argc; i++)
            invalid |= service_check_file(argv[i]);
        if (!invalid) {
            if (argc == 3)
                WRITE_LIT(1, "Service file is valid.\n");
            else
                WRITE_LIT(1, "Service files are valid.\n");
        }
        return invalid;
    }
    if (strcmp(cmd, "list") == 0 && argc == 3 && strcmp(argv[2], "--names") == 0)
        return read_services(cmd, NULL, 1);
    if (strcmp(cmd, "show") == 0 || strcmp(cmd, "is-enabled") == 0) {
        if (argc == 3)
            return read_services(cmd, argv[2], 0);
        usage(2);
        return 1;
    }
    if (argc != 2) {
        usage(2);
        return 1;
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 ||
        strcmp(cmd, "-h") == 0) {
        usage(1);
        return 0;
    }
    if (strcmp(cmd, "version") == 0 || strcmp(cmd, "--version") == 0) {
        WRITE_LIT(1, LEBINIT_BANNER "\n");
        return 0;
    }
    if (strcmp(cmd, "list") == 0)
        return read_services(cmd, NULL, 0);
    if (strcmp(cmd, "shutdown") == 0)
        sig = SIGUSR1;
    else if (strcmp(cmd, "reboot") == 0)
        sig = SIGUSR2;
    else if (strcmp(cmd, "soft-reboot") == 0)
        sig = SIGTERM;
    else {
        WRITE_LIT(2, "lebinit: unknown command '");
        write(2, cmd, strlen(cmd));
        WRITE_LIT(2, "'\n");
        usage(2);
        return 1;
    }

    if (kill(1, sig) < 0) {
        WRITE_LIT(2, "lebinit: failed to signal init\n");
        return 1;
    }
    console_switch(0);
    return 0;
}
