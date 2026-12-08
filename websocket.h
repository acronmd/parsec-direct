#pragma once
#include <curl/curl.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    CURL *curl;
    curl_socket_t socket;
} WebSocket;

bool ws_open(WebSocket *ws, const char *token);
bool ws_send(WebSocket *ws, const char *text);
bool ws_read(WebSocket *ws, char *text, size_t capacity, double deadline);
void ws_close(WebSocket *ws);
