#pragma once
#include "online.h"
#include "websocket.h"
#include <netinet/in.h>

const char *native_negotiate(const OnlineSession *session, const OnlineComputer *peer,
                             struct sockaddr_in local, const struct sockaddr_in6 *local6, int media, WebSocket *connection, char *config, size_t size,
                             void (*status)(const char *));
