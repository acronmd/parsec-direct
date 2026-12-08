#include "websocket.h"
#include "online.h"
#include <switch.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

extern bool nx_running(void);
extern double nx_time(void);

static bool transfer(WebSocket *ws, void *bytes, size_t length, bool send, double deadline)
{
    unsigned char *cursor = bytes;
    while (length && nx_time() < deadline && nx_running()) {
        size_t count = 0;
        CURLcode result = send ? curl_easy_send(ws->curl, cursor, length, &count)
                               : curl_easy_recv(ws->curl, cursor, length, &count);
        if (result == CURLE_AGAIN) {
            struct pollfd fd = {.fd = ws->socket, .events = send ? POLLOUT : POLLIN};
            if (poll(&fd, 1, 50) < 0 || (fd.revents & (POLLERR | POLLNVAL)))
                return false;
            continue;
        }
        if (result != CURLE_OK || !count)
            return false;
        cursor += count;
        length -= count;
    }
    return length == 0;
}

static void base64(const unsigned char *in, size_t length, char *out)
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < length; i += 3) {
        unsigned a = in[i], b = i + 1 < length ? in[i + 1] : 0;
        unsigned c = i + 2 < length ? in[i + 2] : 0;
        *out++ = digits[a >> 2];
        *out++ = digits[((a & 3) << 4) | (b >> 4)];
        *out++ = i + 1 < length ? digits[((b & 15) << 2) | (c >> 6)] : '=';
        *out++ = i + 2 < length ? digits[c & 63] : '=';
    }
    *out = 0;
}

bool ws_open(WebSocket *ws, const char *token)
{
    const char *host = "kessel-ws.parsec.app";
    ws->curl = curl_easy_init();
    if (!ws->curl)
        return false;
    curl_easy_setopt(ws->curl, CURLOPT_URL, "https://kessel-ws.parsec.app/");
    curl_easy_setopt(ws->curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(ws->curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(ws->curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(ws->curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(ws->curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(ws->curl, CURLOPT_TIMEOUT, 10L);
    if (curl_easy_perform(ws->curl) != CURLE_OK ||
        curl_easy_getinfo(ws->curl, CURLINFO_ACTIVESOCKET, &ws->socket) != CURLE_OK ||
        ws->socket == CURL_SOCKET_BAD)
        return false;

    char *encoded = curl_easy_escape(ws->curl, token, 0);
    if (!encoded)
        return false;
    unsigned char nonce[16], hash[20];
    char key[25], accept[29], material[64], request[3600], response[4096];
    randomGet(nonce, sizeof(nonce));
    base64(nonce, sizeof(nonce), key);
    snprintf(material, sizeof(material), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1CalculateHash(hash, material, strlen(material));
    base64(hash, sizeof(hash), accept);
    int length = snprintf(request, sizeof(request),
        "GET /?session_id=%s&role=client&version=1&build=lowlat-client&sdk_version=0 HTTP/1.1\r\n"
        "Host: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", encoded, host, key);
    online_clear(encoded, strlen(encoded));
    curl_free(encoded);
    double deadline = nx_time() + 8000;
    bool sent = length > 0 && (size_t)length < sizeof(request) &&
                transfer(ws, request, length, true, deadline);
    online_clear(request, sizeof(request));
    if (!sent)
        return false;
    for (size_t i = 0; i < sizeof(response) - 1; ++i) {
        if (!transfer(ws, response + i, 1, false, deadline))
            return false;
        if (i < 3 || memcmp(response + i - 3, "\r\n\r\n", 4))
            continue;
        response[i + 1] = 0;
        if (strncmp(response, "HTTP/1.1 101 ", 13))
            return false;
        char *line = strstr(response, "\r\n") + 2;
        while (*line != '\r') {
            char *end = strstr(line, "\r\n");
            if (!end)
                return false;
            *end = 0;
            const char *field = "Sec-WebSocket-Accept:";
            size_t field_size = strlen(field);
            if (!strncasecmp(line, field, field_size)) {
                line += field_size;
                while (*line == ' ' || *line == '\t')
                    ++line;
                return !strcmp(line, accept);
            }
            line = end + 2;
        }
        return false;
    }
    return false;
}

static bool send_frame(WebSocket *ws, unsigned opcode, const char *data, size_t length)
{
    unsigned char frame[4104];
    if (length > 4096 || (opcode >= 8 && length > 125))
        return false;
    size_t offset = 2;
    frame[0] = 0x80 | opcode;
    frame[1] = 0x80 | (length < 126 ? length : 126);
    if (length >= 126) {
        frame[offset++] = length >> 8;
        frame[offset++] = length;
    }
    unsigned char *mask = frame + offset;
    randomGet(mask, 4);
    offset += 4;
    for (size_t i = 0; i < length; ++i)
        frame[offset + i] = (unsigned char)data[i] ^ mask[i % 4];
    return transfer(ws, frame, offset + length, true, nx_time() + 3000);
}

bool ws_send(WebSocket *ws, const char *text)
{
    return send_frame(ws, 1, text, strlen(text));
}

bool ws_read(WebSocket *ws, char *text, size_t capacity, double deadline)
{
    size_t used = 0;
    bool fragmented = false;
    while (nx_time() < deadline) {
        unsigned char header[2];
        if (!transfer(ws, header, 2, false, deadline) || (header[0] & 0x70) || (header[1] & 0x80))
            return false;
        unsigned opcode = header[0] & 15;
        bool final = (header[0] & 0x80) != 0;
        size_t length = header[1];
        if (length == 127)
            return false;
        if (length == 126) {
            unsigned char extra[2];
            if (!transfer(ws, extra, 2, false, deadline))
                return false;
            length = extra[0] * 256U + extra[1];
        }
        if (opcode >= 8) {
            char control[125];
            if (!final || length > sizeof(control) ||
                !transfer(ws, control, length, false, deadline))
                return false;
            if (opcode == 8)
                return false;
            if (opcode == 9 && !send_frame(ws, 10, control, length))
                return false;
            continue;
        }
        if (opcode != (fragmented ? 0U : 1U) || length >= capacity - used ||
            !transfer(ws, text + used, length, false, deadline))
            return false;
        used += length;
        if (final) {
            text[used] = 0;
            return true;
        }
        fragmented = true;
    }
    return false;
}

void ws_close(WebSocket *ws)
{
    if (ws->curl)
        curl_easy_cleanup(ws->curl);
}
