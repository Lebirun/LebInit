#include <unistd.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <stddef.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <lebirun.h>
#include <limits.h>
#include "service.h"
#include "log.h"

#define AUTH_WARM_TRIES 5
#define SERVICE_BOOTSTRAP_SIZE 2048
#define SERVICE_PATH_PREFIX SERVICES_DIR "/"

typedef struct {
    size_t mapping_size;
} service_storage_t;

typedef struct {
    DIR *stream;
    char *path;
    size_t capacity;
    char local_path[sizeof(SERVICE_PATH_PREFIX) - 1 + 64];
} service_directory_t;

static union {
    uint64_t alignment;
    unsigned char data[SERVICE_BOOTSTRAP_SIZE];
} service_bootstrap;
static int service_bootstrap_used;

static int size_add_checked(size_t left, size_t right, size_t *result)
{
    if (right > (size_t)-1 - left)
        return -1;
    *result = left + right;
    return 0;
}

static int size_mul_checked(size_t left, size_t right, size_t *result)
{
    if (left && right > (size_t)-1 / left)
        return -1;
    *result = left * right;
    return 0;
}

static void service_storage_release(lservice_t *svcs)
{
    service_storage_t *storage;

    if (!svcs)
        return;
    storage = (service_storage_t *)(void *)svcs - 1;
    if (storage->mapping_size) {
        munmap(storage, storage->mapping_size);
    } else {
        service_bootstrap_used = 0;
    }
}

static void service_exec_error(const char *path)
{
    int error;

    error = errno;
    write(2, "LebInit: exec ", sizeof("LebInit: exec ") - 1);
    write(2, path, strlen(path));
    write(2, " failed with errno ", sizeof(" failed with errno ") - 1);
    write_number(2, error);
    write(2, "\n", 1);
}

static void service_console_error(int console_num)
{
    write(2, "LebInit: console_setid(",
          sizeof("LebInit: console_setid(") - 1);
    write_number(2, console_num);
    write(2, ") failed\n", sizeof(") failed\n") - 1);
}

static int service_exec_available(const char *path)
{
    unsigned char header[4];
    int fd;
    int size;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    size = read(fd, header, sizeof(header));
    close(fd);
    if (size != (int)sizeof(header))
        return -1;
    if (header[0] != 0x7F || header[1] != 'E' ||
        header[2] != 'L' || header[3] != 'F')
        return -1;
    return 0;
}

static int service_console_available(int console_num)
{
    char digits[sizeof(unsigned int) * 3];
    char path[sizeof("/dev/tty") + sizeof(digits)];
    struct vt_mode mode;
    unsigned int number;
    int digit_count;
    int position;
    int display_mode;
    int fd;
    int i;

    memcpy(path, "/dev/tty", 8);
    number = (unsigned int)console_num;
    digit_count = 0;
    do {
        digits[digit_count++] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    position = 8;
    for (i = digit_count - 1; i >= 0; i--)
        path[position++] = digits[i];
    path[position] = '\0';
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 1;
    display_mode = KD_TEXT;
    memset(&mode, 0, sizeof(mode));
    if (ioctl(fd, KDGETMODE, &display_mode) < 0 ||
        ioctl(fd, VT_GETMODE, &mode) < 0) {
        close(fd);
        return 1;
    }
    close(fd);
    return display_mode == KD_TEXT && mode.mode != VT_PROCESS;
}

static int warm_auth_file(const char *path)
{
    int fd;
    char buf[512];
    int n;
    int total;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    total = 0;
    for (;;) {
        n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += n;
    }
    close(fd);

    if (total > 0)
        return 0;
    return -1;
}

static int warm_auth_files(const volatile sig_atomic_t *power_action)
{
    int i;

    for (i = 0; i < AUTH_WARM_TRIES && !*power_action; i++) {
        if (warm_auth_file("/etc/passwd") == 0 &&
            warm_auth_file("/etc/shadow") == 0)
            return 0;
        sleep(1);
    }
    return -1;
}

static int get_num_consoles(void)
{
    int fd;
    char buf[256];
    int n;
    char *p;
    int val;

    val = 2;

    fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0)
        return val;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return val;
    buf[n] = '\0';

    p = strstr(buf, "consoles=");
    if (p) {
        p += 9;
        val = atoi(p);
        if (val < 1)
            val = 1;
        if (val > 16)
            val = 16;
    }
    return val;
}

static int service_spawn(lservice_t *svc, int instance, int stopping)
{
    int pid;
    char num_str[4];
    char *argv[4];
    char *envp[2];
    int console;

    pid = fork();
    if (pid != 0)
        return pid;

    console = -1;
    if (instance >= 0) {
        if (instance >= 10) {
            num_str[0] = '0' + instance / 10;
            num_str[1] = '0' + instance % 10;
            num_str[2] = '\0';
        } else {
            num_str[0] = '0' + instance;
            num_str[1] = '\0';
        }
        argv[0] = svc->exec_start;
        argv[1] = num_str;
        argv[2] = NULL;
        if (strcmp(svc->exec_start, GETTY_PATH) != 0)
            console = instance;
    } else {
        argv[0] = SHELL_PATH;
        argv[1] = "-c";
        argv[2] = stopping ? svc->exec_stop : svc->exec_start;
        argv[3] = NULL;
        if (!stopping)
            console = svc->console;
    }

    if (instance < 0 || console >= 0) {
        if (setsid() < 0 && (stopping || svc->type == SVC_TYPE_ONESHOT))
            _exit(126);
    }
    if (console >= 0) {
        if (console_setid(console) < 0) {
            service_console_error(console);
            _exit(126);
        }
        ioctl(0, TIOCSCTTY, 0);
        tcsetpgrp(0, getpid());
    }
    if (*svc->working_directory && chdir(svc->working_directory) < 0) {
        log_fail(svc->working_directory);
        _exit(126);
    }
    envp[0] = stopping ? NULL : "TERM=linux";
    envp[1] = NULL;
    execve(argv[0], argv, envp);
    service_exec_error(argv[0]);
    _exit(127);
}

static void strip_trailing(char *s)
{
    int len;

    len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
           s[len - 1] == '\n' || s[len - 1] == '\r'))
        s[--len] = '\0';
}

static char *skip_space(char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

static int parse_integer(const char *value, int minimum)
{
    char *end;
    long seconds;

    errno = 0;
    seconds = strtol(value, &end, 10);
    if (end == value || *end || errno == ERANGE ||
        seconds < minimum || seconds > INT_MAX)
        return -1;
    return (int)seconds;
}

static void service_config_error(const char *path, const char *reason)
{
    write(2, path, strlen(path));
    write(2, ": ", 2);
    write(2, reason, strlen(reason));
    write(2, "\n", 1);
}

static const char *service_open_config(const char *path, int *fd, size_t *size)
{
    struct stat st;
    const char *error;

    *fd = open(path, O_RDONLY | O_NONBLOCK);
    if (*fd < 0)
        return "cannot open service file";

    if (fstat(*fd, &st) < 0)
        error = "cannot read file metadata";
    else if (!S_ISREG(st.st_mode))
        error = "expected a regular file";
    else if (st.st_size <= 0)
        error = "empty service file";
    else if (size_add_checked((size_t)st.st_size, 1, size) < 0)
        error = "service file is too large";
    else
        return NULL;

    close(*fd);
    return error;
}

static const char *service_read_config(int fd, char *data, size_t size)
{
    size_t length;
    ssize_t n;
    char extra;

    length = 0;
    while (length < size - 1) {
        n = read(fd, data + length, size - 1 - length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return "cannot read service file";
        if (n == 0)
            return "service file changed while being read";
        length += n;
    }
    do {
        n = read(fd, &extra, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return "cannot read service file";
    if (n > 0)
        return "service file changed while being read";
    if (memchr(data, '\0', length))
        return "unexpected NUL byte";
    data[length] = '\0';
    return NULL;
}

static int parse_boolean(const char *value)
{
    if (strcmp(value, "yes") == 0 || strcmp(value, "1") == 0 ||
        strcmp(value, "true") == 0)
        return 1;
    if (strcmp(value, "no") == 0 || strcmp(value, "0") == 0 ||
        strcmp(value, "false") == 0)
        return 0;
    return -1;
}

static const char *parse_lservice(char *config_data, lservice_t *svc)
{
    char *line;
    char *next;
    char *eq;
    char *key;
    char *val;
    int in_about;
    int in_exec;
    int in_health;

    memset(svc, 0, sizeof(*svc));
    svc->name = "";
    svc->description = "";
    svc->exec_start = "";
    svc->exec_stop = "";
    svc->working_directory = "";
    svc->after = "";
    svc->before = "";
    svc->start_msg = "";
    svc->ok_msg = "";
    svc->type = SVC_TYPE_DAEMON;
    svc->restart = SVC_RESTART_NO;
    svc->restart_delay = 3;
    svc->stop_timeout = 5;
    svc->instances = SVC_INSTANCES_NONE;
    svc->process.pid = -1;
    svc->enabled = 1;
    svc->console = -1;

    in_about = 0;
    in_exec = 0;
    in_health = 0;

    line = config_data;
    while (line) {
        next = strchr(line, '\n');
        if (next) {
            *next = '\0';
            next++;
        }

        strip_trailing(line);
        key = skip_space(line);

        if (*key == '#' || *key == ';' || *key == '\0') {
            line = next;
            continue;
        }

        if (strcmp(key, "[About]") == 0) {
            in_about = 1;
            in_exec = 0;
            in_health = 0;
            line = next;
            continue;
        }
        if (strcmp(key, "[Exec]") == 0) {
            in_about = 0;
            in_exec = 1;
            in_health = 0;
            line = next;
            continue;
        }
        if (strcmp(key, "[Health]") == 0) {
            in_about = 0;
            in_exec = 0;
            in_health = 1;
            line = next;
            continue;
        }
        if (*key == '[') {
            in_about = 0;
            in_exec = 0;
            in_health = 0;
            line = next;
            continue;
        }

        eq = strchr(line, '=');
        if (!eq) {
            if (in_about || in_exec || in_health)
                return "expected a key=value setting";
            line = next;
            continue;
        }

        *eq = '\0';
        strip_trailing(line);
        key = skip_space(line);
        val = skip_space(eq + 1);

        if (in_about) {
            if (strcmp(key, "Name") == 0)
                svc->name = val;
            else if (strcmp(key, "Description") == 0)
                svc->description = val;
            else if (strcmp(key, "StartMsg") == 0)
                svc->start_msg = val;
            else if (strcmp(key, "OkMsg") == 0)
                svc->ok_msg = val;
            else if (strcmp(key, "Silent") == 0) {
                svc->silent = parse_boolean(val);
                if (svc->silent < 0)
                    return "invalid Silent value";
            } else if (strcmp(key, "Enabled") == 0) {
                svc->enabled = parse_boolean(val);
                if (svc->enabled < 0)
                    return "invalid Enabled value";
            }
        } else if (in_exec) {
            if (strcmp(key, "Start") == 0)
                svc->exec_start = val;
            else if (strcmp(key, "Stop") == 0)
                svc->exec_stop = val;
            else if (strcmp(key, "WorkingDirectory") == 0)
                svc->working_directory = val;
            else if (strcmp(key, "StartTimeout") == 0) {
                svc->start_timeout = parse_integer(val, 0);
                if (svc->start_timeout < 0)
                    return "invalid StartTimeout";
            } else if (strcmp(key, "StopTimeout") == 0) {
                svc->stop_timeout = parse_integer(val, 1);
                if (svc->stop_timeout < 0)
                    return "invalid StopTimeout";
            } else if (strcmp(key, "Type") == 0) {
                if (strcmp(val, "oneshot") == 0)
                    svc->type = SVC_TYPE_ONESHOT;
                else if (strcmp(val, "forking") == 0)
                    svc->type = SVC_TYPE_FORKING;
                else if (strcmp(val, "daemon") == 0)
                    svc->type = SVC_TYPE_DAEMON;
                else
                    return "invalid Type";
            } else if (strcmp(key, "Instances") == 0) {
                if (strcmp(val, "auto") == 0)
                    svc->instances = SVC_INSTANCES_AUTO;
                else if (strcmp(val, "single") == 0 ||
                         strcmp(val, "none") == 0 || strcmp(val, "no") == 0)
                    svc->instances = SVC_INSTANCES_NONE;
                else
                    return "invalid Instances value";
            } else if (strcmp(key, "Console") == 0) {
                svc->console = parse_integer(val, 0);
                if (svc->console < 0)
                    return "invalid Console value";
            }
        } else if (in_health) {
            if (strcmp(key, "Restart") == 0) {
                if (strcmp(val, "always") == 0)
                    svc->restart = SVC_RESTART_ALWAYS;
                else if (strcmp(val, "on-failure") == 0)
                    svc->restart = SVC_RESTART_ONFAIL;
                else if (strcmp(val, "no") == 0 || strcmp(val, "never") == 0)
                    svc->restart = SVC_RESTART_NO;
                else
                    return "invalid Restart policy";
            } else if (strcmp(key, "RestartDelay") == 0) {
                svc->restart_delay = parse_integer(val, 0);
                if (svc->restart_delay < 0)
                    return "invalid RestartDelay";
            } else if (strcmp(key, "After") == 0) {
                svc->after = val;
            } else if (strcmp(key, "Before") == 0) {
                svc->before = val;
            }
        }

        line = next;
    }

    if (!*svc->name)
        return "missing Name in [About]";
    if (!*svc->exec_start)
        return "missing Start in [Exec]";
    if (svc->start_timeout &&
        (svc->type != SVC_TYPE_ONESHOT || svc->instances == SVC_INSTANCES_AUTO))
        return "StartTimeout requires a single-instance oneshot service";
    return NULL;
}

int service_check_file(const char *path)
{
    lservice_t svc;
    const char *error;
    char *data;
    size_t size;
    int fd;

    error = service_open_config(path, &fd, &size);
    if (!error) {
        data = malloc(size);
        if (data) {
            error = service_read_config(fd, data, size);
            if (!error)
                error = parse_lservice(data, &svc);
            free(data);
        } else {
            error = "out of memory";
        }
        close(fd);
    }
    if (error) {
        service_config_error(path, error);
        return 1;
    }
    return 0;
}

static int service_next_file(service_directory_t *dir)
{
    struct dirent *entry;
    const char *name;
    size_t length;
    size_t prefix;
    size_t required;
    char *path;

    prefix = sizeof(SERVICE_PATH_PREFIX) - 1;
    for (;;) {
        errno = 0;
        entry = readdir(dir->stream);
        if (!entry)
            return errno ? -1 : 0;
        name = (const char *)entry + offsetof(struct dirent, d_name);
        length = strlen(name);
        if (length < sizeof(".lservice") - 1 ||
            strcmp(name + length - (sizeof(".lservice") - 1), ".lservice") != 0)
            continue;
        if (size_add_checked(prefix + 1, length, &required) < 0)
            return -1;
        if (required > dir->capacity) {
            path = malloc(required);
            if (!path)
                return -1;
            if (dir->path != dir->local_path)
                free(dir->path);
            memcpy(path, SERVICE_PATH_PREFIX, prefix);
            dir->path = path;
            dir->capacity = required;
        }
        memcpy(dir->path + prefix, name, length + 1);
        return 1;
    }
}

static int services_measure(service_directory_t *dir, size_t *config_size)
{
    struct stat st;
    int count;
    int result;
    size_t capacity;

    *config_size = 0;
    count = 0;
    while ((result = service_next_file(dir)) > 0) {
        if (count == INT_MAX)
            return -1;
        count++;
        if (stat(dir->path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
            continue;
        if (size_add_checked((size_t)st.st_size, 1, &capacity) < 0 ||
            size_add_checked(*config_size, capacity, config_size) < 0)
            return -1;
    }
    return result < 0 ? -1 : count;
}

static int service_list_contains(const char *list, const char *name)
{
    size_t length;
    size_t token_length;

    if (strcmp(list, name) == 0)
        return 1;
    length = strlen(name);
    while (*list) {
        list += strspn(list, " ,\t");
        token_length = strcspn(list, " ,\t");
        if (token_length == length && strncmp(list, name, length) == 0)
            return 1;
        list += token_length;
    }
    return 0;
}

static int service_orders_before(const lservice_t *first, const lservice_t *next)
{
    return service_list_contains(first->before, next->name) ||
           service_list_contains(next->after, first->name);
}

static int service_name_compare(const void *left, const void *right)
{
    const lservice_t *first;
    const lservice_t *next;

    first = left;
    next = right;
    return strcmp(first->name, next->name);
}

static int services_sort(lservice_t *svcs, int count, int *order, int *pending)
{
    int out;
    int i;
    int j;
    int next;
    int fallback;
    int result;

    qsort(svcs, count, sizeof(*svcs), service_name_compare);
    svcs[0].start_order = order;
    for (i = 0; i < count; i++) {
        order[i] = i;
        if (*svcs[i].before || *svcs[i].after)
            break;
    }
    if (i == count)
        return 0;

    for (i = 0; i < count; i++) {
        pending[i] = 0;
        for (j = 0; j < count; j++)
            pending[i] += service_orders_before(&svcs[j], &svcs[i]);
    }

    result = 0;
    for (out = 0; out < count; out++) {
        next = -1;
        fallback = -1;
        for (i = 0; i < count; i++) {
            if (pending[i] < 0)
                continue;
            if (fallback < 0)
                fallback = i;
            if (pending[i] == 0) {
                next = i;
                break;
            }
        }
        if (next < 0) {
            if (result == 0)
                service_config_error(SERVICES_DIR, "service ordering cycle");
            result = -1;
            next = fallback;
        }
        order[out] = next;
        pending[next] = -1;
        for (i = 0; i < count; i++) {
            if (pending[i] > 0 && service_orders_before(&svcs[next], &svcs[i]))
                pending[i]--;
        }
    }
    return result;
}

int services_load(lservice_t **out_svcs, int *invalid)
{
    service_directory_t dir;
    int count;
    int capacity;
    int console_count;
    lservice_t *svcs;
    char *config_storage;
    service_process_t *instance_storage;
    int i;
    int result;
    size_t records_size;
    size_t config_size;
    size_t config_offset;
    size_t config_used;
    int fd;
    const char *error;
    size_t instances_size;
    size_t workspace_size;
    size_t allocation_size;
    size_t mapping_size;
    int *workspace;
    service_storage_t *storage;

    if (!out_svcs)
        return -1;
    *out_svcs = NULL;
    *invalid = 0;
    dir.stream = opendir(SERVICES_DIR);
    if (!dir.stream)
        return errno == ENOENT ? 0 : -1;
    dir.path = dir.local_path;
    dir.capacity = sizeof(dir.local_path);
    memcpy(dir.path, SERVICE_PATH_PREFIX, sizeof(SERVICE_PATH_PREFIX) - 1);
    svcs = NULL;
    count = services_measure(&dir, &config_size);
    if (count <= 0)
        goto done;
    capacity = count;
    count = -1;
    console_count = get_num_consoles();
    if (size_mul_checked((size_t)capacity, sizeof(lservice_t),
                         &records_size) < 0)
        goto done;
    if (size_mul_checked((size_t)capacity, (size_t)console_count,
                         &instances_size) < 0 ||
        size_mul_checked(instances_size, sizeof(*instance_storage), &instances_size) < 0 ||
        size_mul_checked((size_t)capacity, 2 * sizeof(int), &workspace_size) < 0)
        goto done;
    allocation_size = sizeof(service_storage_t);
    if (size_add_checked(allocation_size, records_size, &allocation_size) < 0 ||
        size_add_checked(allocation_size, config_size,
                         &allocation_size) < 0 ||
        size_add_checked(allocation_size, instances_size,
                         &allocation_size) < 0 ||
        size_add_checked(allocation_size, workspace_size,
                         &allocation_size) < 0 ||
        size_add_checked(allocation_size, 4095, &mapping_size) < 0)
        goto done;
    mapping_size &= ~(size_t)4095;
    if (allocation_size <= sizeof(service_bootstrap.data) &&
        !service_bootstrap_used) {
        storage = (service_storage_t *)(void *)service_bootstrap.data;
        memset(storage, 0, allocation_size);
        storage->mapping_size = 0;
        service_bootstrap_used = 1;
    } else {
        storage = mmap((void *)0, mapping_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (storage == MAP_FAILED)
            goto done;
        storage->mapping_size = mapping_size;
    }
    svcs = (lservice_t *)(void *)(storage + 1);
    instance_storage = (service_process_t *)(void *)((char *)svcs + records_size);
    workspace = (int *)(void *)((char *)instance_storage + instances_size);
    config_storage = (char *)workspace + workspace_size;
    count = 0;
    config_offset = 0;
    rewinddir(dir.stream);
    while ((result = service_next_file(&dir)) > 0) {
        if (count >= capacity) {
            service_config_error(dir.path, "service directory changed while being loaded");
            *invalid = 1;
            break;
        }
        error = service_open_config(dir.path, &fd, &config_used);
        if (!error) {
            if (config_used > config_size - config_offset)
                error = "service files changed while being loaded";
            else
                error = service_read_config(fd, config_storage + config_offset, config_used);
            close(fd);
            if (!error)
                error = parse_lservice(config_storage + config_offset, &svcs[count]);
        }
        if (error) {
            service_config_error(dir.path, error);
            *invalid = 1;
            continue;
        }
        for (i = 0; i < count; i++) {
            if (strcmp(svcs[i].name, svcs[count].name) == 0)
                break;
        }
        if (i < count) {
            service_config_error(dir.path, "duplicate service name");
            *invalid = 1;
            continue;
        }
        if (svcs[count].instances == SVC_INSTANCES_AUTO) {
            svcs[count].instance_processes = instance_storage + (size_t)count * console_count;
            svcs[count].instance_count = console_count;
        }
        count++;
        config_offset += config_used;
    }
    if (result < 0)
        count = -1;
    if (count > 0) {
        if (services_sort(svcs, count, workspace, workspace + capacity) < 0)
            *invalid = 1;
        *out_svcs = svcs;
    }

done:
    closedir(dir.stream);
    if (dir.path != dir.local_path)
        free(dir.path);
    if (count <= 0)
        service_storage_release(svcs);
    return count;
}

void services_free(lservice_t *svcs)
{
    service_storage_release(svcs);
}

static time_t monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000 + 1;
}

static int service_launch(lservice_t *svc, service_process_t *process,
                          int instance)
{
    int delay;

    process->deadline = 0;
    process->pid = service_spawn(svc, instance, 0);
    if (process->pid > 0) {
        if (instance < 0) {
            svc->started = 1;
            if (svc->type == SVC_TYPE_ONESHOT && svc->start_timeout)
                process->deadline = monotonic_ms() + (time_t)svc->start_timeout * 1000;
        }
        return 0;
    }
    if (svc->restart != SVC_RESTART_NO) {
        delay = svc->restart_delay ? svc->restart_delay : 1;
        process->deadline = monotonic_ms() + (time_t)delay * 1000;
    }
    return -1;
}

static void service_record_exit(lservice_t *svc, service_process_t *process,
                                int status)
{
    int success;
    int timed_out;
    int delay;

    timed_out = process->deadline < 0;
    success = !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    process->pid = -1;
    process->deadline = 0;
    if (process == &svc->process)
        svc->started = svc->type == SVC_TYPE_ONESHOT && success;
    if (svc->restart == SVC_RESTART_ALWAYS ||
        (svc->restart == SVC_RESTART_ONFAIL && !success)) {
        delay = svc->restart_delay;
        if (!success && !delay)
            delay = 1;
        process->deadline = monotonic_ms() + (time_t)delay * 1000;
        if (process->deadline == 0)
            process->deadline = 1;
    }
    if (!success && !timed_out && !svc->silent)
        log_fail(svc->name);
}

static void kill_command(int pid)
{
    if (kill(-pid, SIGKILL) < 0)
        kill(pid, SIGKILL);
}

static void service_start_timed_out(lservice_t *svc)
{
    svc->process.deadline = -1;
    svc->started = 0;
    if (!svc->silent) {
        log_warn("Service start command timed out");
        log_warn(svc->name);
    }
    kill_command(svc->process.pid);
}

static int wait_for_command(int pid, int *status, time_t deadline,
                            const volatile sig_atomic_t *power_action)
{
    struct timespec delay = { 0, 50000000 };
    int result;
    time_t now;

    for (;;) {
        result = waitpid(pid, status, WNOHANG);
        if (result > 0)
            return 0;
        if (result < 0 && errno != EINTR)
            return -1;
        if (power_action && *power_action)
            return 1;
        if (deadline) {
            now = monotonic_ms();
            if (now == 0 || now >= deadline)
                return 1;
        }
        nanosleep(&delay, NULL);
    }
}

void services_start_all(lservice_t *svcs, int count,
                        const volatile sig_atomic_t *power_action)
{
    lservice_t *svc;
    int i;
    int j;
    int first;
    int end;
    int status;
    int result;
    int launched;
    int getty;

    for (i = 0; i < count && !*power_action; i++) {
        svc = &svcs[svcs[0].start_order[i]];
        if (!svc->enabled)
            continue;
        if (!svc->silent) {
            if (*svc->start_msg)
                log_info(svc->start_msg);
            else if (*svc->description)
                log_info(svc->description);
            else
                log_info(svc->name);
        }

        if (svc->instances == SVC_INSTANCES_AUTO) {
            first = 0;
            end = svc->instance_count;
            getty = strcmp(svc->exec_start, GETTY_PATH) == 0;
            if (getty) {
                warm_auth_files(power_action);
                if (*power_action)
                    break;
                if (service_exec_available(svc->exec_start) < 0) {
                    if (!svc->silent)
                        log_fail(svc->exec_start);
                    continue;
                }
                first = console_getcur();
                if (first < 0 || first >= end)
                    first = 0;
                end = first + 1;
                if (!svc->silent)
                    log_ok(*svc->ok_msg ? svc->ok_msg : svc->name);
            }
            svc->started = 1;
            launched = 0;
            for (j = first; j < end && !*power_action; j++) {
                if (getty && !service_console_available(j))
                    continue;
                if (service_launch(svc, &svc->instance_processes[j], j) == 0)
                    launched = 1;
                else if (!svc->silent)
                    log_fail(svc->name);
            }
            if (!getty && launched && !svc->silent)
                log_ok(*svc->ok_msg ? svc->ok_msg : svc->name);
            continue;
        }

        result = service_launch(svc, &svc->process, -1);
        if (result == 0) {
            if (svc->type == SVC_TYPE_ONESHOT) {
                result = wait_for_command(svc->process.pid, &status,
                                          svc->process.deadline, power_action);
                if (result > 0) {
                    if (*power_action)
                        break;
                    service_start_timed_out(svc);
                    continue;
                }
                if (result < 0)
                    status = 1 << 8;
                service_record_exit(svc, &svc->process, status);
                result = svc->started ? 0 : -1;
            }
        } else if (!svc->silent) {
            log_fail(svc->name);
        }
        if (result == 0 && !svc->silent)
            log_ok(*svc->ok_msg ? svc->ok_msg : svc->name);
    }
}

void services_stop_all(lservice_t *svcs, int count)
{
    lservice_t *svc;
    int i;
    int j;
    int pid;
    int status;
    int result;

    for (i = count - 1; i >= 0; i--) {
        svc = &svcs[svcs[0].start_order[i]];
        if (!svc->started)
            continue;
        if (svc->instances == SVC_INSTANCES_NONE && *svc->exec_stop) {
            pid = service_spawn(svc, -1, 1);
            if (pid < 0) {
                log_warn(svc->name);
            } else {
                result = wait_for_command(pid, &status,
                         monotonic_ms() + (time_t)svc->stop_timeout * 1000,
                         NULL);
                if (result > 0) {
                    log_warn("Service stop command timed out");
                    log_warn(svc->name);
                    kill_command(pid);
                } else if (result < 0 || !WIFEXITED(status) ||
                           WEXITSTATUS(status) != 0) {
                    log_fail(svc->name);
                }
            }
        }
        if (svc->process.pid > 0)
            kill(svc->process.pid, SIGTERM);
        for (j = 0; j < svc->instance_count; j++) {
            if (svc->instance_processes[j].pid > 0)
                kill(svc->instance_processes[j].pid, SIGTERM);
        }
    }
}

void services_reap(lservice_t *svcs, int count, int pid, int status)
{
    int i;
    int j;

    for (i = 0; i < count; i++) {
        if (svcs[i].process.pid == pid) {
            service_record_exit(&svcs[i], &svcs[i].process, status);
            return;
        }
        for (j = 0; j < svcs[i].instance_count; j++) {
            if (svcs[i].instance_processes[j].pid == pid) {
                service_record_exit(&svcs[i], &svcs[i].instance_processes[j], status);
                return;
            }
        }
    }
}

static time_t service_update_process(lservice_t *svc, service_process_t *process,
                                     int instance, int getty,
                                     int active_console, time_t now)
{
    if (process->pid > 0) {
        if (process->deadline > 0 && (!now || process->deadline <= now))
            service_start_timed_out(svc);
    } else if (process->pid == 0) {
        if (!getty)
            return 0;
        if (instance != active_console || !service_console_available(instance))
            return now + 1000;
        service_launch(svc, process, instance);
    } else if (process->deadline && (!now || process->deadline <= now)) {
        if (getty && !service_console_available(instance)) {
            process->pid = 0;
            process->deadline = 0;
            return now + 1000;
        }
        service_launch(svc, process, instance);
    }
    return process->deadline > 0 ? process->deadline : 0;
}

time_t services_update(lservice_t *svcs, int count)
{
    lservice_t *svc;
    time_t now;
    time_t next;
    time_t deadline;
    int active_console;
    int console_checked;
    int getty;
    int i;
    int j;

    if (count <= 0)
        return -1;
    now = monotonic_ms();
    next = 0;
    active_console = -1;
    console_checked = 0;
    for (i = 0; i < count; i++) {
        svc = &svcs[i];
        if (svc->instances == SVC_INSTANCES_NONE) {
            deadline = service_update_process(svc, &svc->process, -1, 0, -1, now);
            if (deadline && (!next || deadline < next))
                next = deadline;
            continue;
        }
        if (!svc->started || svc->restart == SVC_RESTART_NO)
            continue;
        getty = strcmp(svc->exec_start, GETTY_PATH) == 0;
        for (j = 0; j < svc->instance_count; j++) {
            if (getty && !console_checked && svc->instance_processes[j].pid == 0) {
                active_console = console_getcur();
                console_checked = 1;
            }
            deadline = service_update_process(svc, &svc->instance_processes[j], j,
                                              getty, active_console, now);
            if (deadline && (!next || deadline < next))
                next = deadline;
        }
    }
    if (!next)
        return -1;
    now = monotonic_ms();
    return next > now ? next - now : 0;
}
