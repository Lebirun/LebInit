#ifndef LEBINIT_SERVICE_H
#define LEBINIT_SERVICE_H

#include <signal.h>
#include <time.h>

#define SHELL_PATH "/bin/sh"
#define GETTY_PATH "/sbin/getty"
#define SERVICES_DIR "/etc/lebinit/services"

#define SVC_TYPE_ONESHOT  0
#define SVC_TYPE_DAEMON   1
#define SVC_TYPE_FORKING  2

#define SVC_RESTART_NO        0
#define SVC_RESTART_ALWAYS    1
#define SVC_RESTART_ONFAIL    2

#define SVC_INSTANCES_NONE  0
#define SVC_INSTANCES_AUTO  1

typedef struct {
    int pid;
    time_t deadline;
} service_process_t;

typedef struct {
    char *name;
    char *description;
    char *exec_start;
    char *exec_stop;
    char *working_directory;
    char *after;
    char *before;
    char *start_msg;
    char *ok_msg;
    int type;
    int restart;
    int restart_delay;
    int start_timeout;
    int stop_timeout;
    int instances;
    service_process_t process;
    service_process_t *instance_processes;
    int *start_order;
    int instance_count;
    int started;
    int silent;
    int enabled;
    int console;
} lservice_t;

int services_load(lservice_t **out_svcs, int *invalid);
int service_check_file(const char *path);
void services_free(lservice_t *svcs);
void services_start_all(lservice_t *svcs, int count,
                        const volatile sig_atomic_t *power_action);
void services_stop_all(lservice_t *svcs, int count);
void services_reap(lservice_t *svcs, int count, int pid, int status);
time_t services_update(lservice_t *svcs, int count);

#endif
