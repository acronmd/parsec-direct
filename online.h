#pragma once

#include <stddef.h>

typedef struct {
    char name[64];
    char peer[128];
    char secret[128];
} OnlineComputer;

typedef struct {
    char token[1024];
} OnlineSession;

void online_clear(void *buffer, size_t length);
int online_login(OnlineSession *session, const char *email, const char *password, const char *code);
int online_list(const OnlineSession *session, OnlineComputer *computers, size_t capacity, size_t *count);
int online_logout(OnlineSession *session);
