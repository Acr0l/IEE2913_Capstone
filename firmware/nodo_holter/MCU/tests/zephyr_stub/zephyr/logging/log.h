#ifndef STUB_LOG_H_
#define STUB_LOG_H_
#include <stdio.h>
#define LOG_LEVEL_INF 3
#define LOG_MODULE_REGISTER(n, l)
extern int stub_log_enabled;
#define LOG_INF(...) do { if (stub_log_enabled) { fprintf(stderr, "[INF] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define LOG_WRN(...) do { if (stub_log_enabled) { fprintf(stderr, "[WRN] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define LOG_ERR(...) do { if (stub_log_enabled) { fprintf(stderr, "[ERR] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#endif
