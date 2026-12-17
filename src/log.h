#ifndef LEBINIT_LOG_H
#define LEBINIT_LOG_H

void log_info(const char *msg);
void log_ok(const char *msg);
void log_warn(const char *msg);
void log_fail(const char *msg);
void write_number(int fd, int value);

#endif
