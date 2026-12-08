#include "native.h"
#include "websocket.h"
#include "cJSON.h"
#include "frame.h"
#include <switch.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

extern bool nx_running(void);
extern double nx_time(void);
extern int nx_send(const unsigned char *, size_t, const unsigned char *, uint16_t, bool, bool);
extern size_t nx_make_mapping_probe(unsigned char *, size_t, const char *, const char *,
                                    const char *, const unsigned char *);
extern bool nx_stun_mapped(const unsigned char *, size_t, const unsigned char *, void *, uint16_t *);

static bool public_candidate(int fd, const char *host, const char *port_name, struct sockaddr_in *mapped)
{
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *servers = NULL;
    if (getaddrinfo(host, port_name, &hints, &servers))
        return false;
    struct sockaddr_in server;
    memcpy(&server, servers->ai_addr, sizeof(server));
    freeaddrinfo(servers);
    unsigned char request[20] = {0, 1, 0, 0, 0x21, 0x12, 0xa4, 0x42};
    randomGet(request + 8, 12);
    for (unsigned retry = 0; retry < 3 && nx_running(); ++retry) {
        if (sendto(fd, request, sizeof(request), 0, (struct sockaddr *)&server, sizeof(server)) < 0)
            break;
        double deadline = nx_time() + 400;
        while (nx_time() < deadline && nx_running()) {
            struct pollfd poll_fd = {.fd = fd, .events = POLLIN};
            if (poll(&poll_fd, 1, 50) <= 0)
                continue;
            unsigned char packet[1024];
            struct sockaddr_in source = {0};
            socklen_t length = sizeof(source);
            ssize_t read = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&source, &length);
            uint16_t port;
            if (read > 0 && source.sin_addr.s_addr == server.sin_addr.s_addr &&
                source.sin_port == server.sin_port &&
                nx_stun_mapped(packet, (size_t)read, request + 8, &mapped->sin_addr, &port)) {
                mapped->sin_family = AF_INET;
                mapped->sin_port = htons(port);
                return true;
            }
        }
    }
    return false;
}

static const char *field(const cJSON *object, const char *key)
{
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
    return value ? value : "";
}

static bool copy_field(char out[129], const cJSON *object, const char *key)
{
    const char *value = field(object, key);
    size_t length = strlen(value);
    if (!length || length > 128)
        return false;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)value[i] < 33 || (unsigned char)value[i] > 126)
            return false;
    memcpy(out, value, length + 1);
    return true;
}

static bool copy_media_key(char out[129], const char *value, unsigned cipher)
{
    // The credential may include trailing data. BUD consumes only the
    // leading key and its four-byte nonce prefix.
    size_t required = cipher == 256 ? 72 : 40;
    if (strspn(value, "0123456789abcdefABCDEF") < required)
        return false;
    memcpy(out, value, required);
    out[required] = 0;
    return true;
}

static void random_hex(char *out, size_t length)
{
    unsigned char bytes[36];
    randomGet(bytes, length);
    for (size_t i = 0; i < length; ++i)
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
}

static void random_ice(char *out, size_t length)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned char bytes[32];
    randomGet(bytes, length);
    for (size_t i = 0; i < length; ++i)
        out[i] = alphabet[bytes[i] & 63];
    out[length] = 0;
}

static bool action(WebSocket *ws, const char *verb, const OnlineComputer *peer,
                   const char *attempt, cJSON *data)
{
    cJSON *message = cJSON_CreateObject();
    cJSON *payload = cJSON_AddObjectToObject(message, "payload");
    bool attached = !data || cJSON_AddItemToObject(payload, "data", data);
    if (!attached)
        cJSON_Delete(data);
    bool ok = attached && cJSON_AddNumberToObject(message, "version", 1) &&
        cJSON_AddStringToObject(message, "action", verb) &&
        cJSON_AddStringToObject(payload, "to", peer->peer) &&
        cJSON_AddStringToObject(payload, "attempt_id", attempt);
    if (ok && !strcmp(verb, "offer"))
        ok = cJSON_AddStringToObject(payload, "secret", peer->secret) != NULL;
    char *text = ok ? cJSON_PrintUnformatted(message) : NULL;
    ok = text && ws_send(ws, text);
    if (text)
        online_clear(text, strlen(text));
    cJSON_free(text);
    cJSON_Delete(message);
    return ok;
}

static cJSON *new_data(void)
{
    return cJSON_Parse("{\"ver_data\":1,\"versions\":{\"p2p\":1,\"bud\":1,\"init\":1,\"video\":1,\"audio\":1,\"control\":1}}");
}

static bool candidate(WebSocket *ws, const OnlineComputer *peer, const char *attempt,
                      const char *ip, unsigned port, bool lan, bool sync)
{
    cJSON *data = new_data();
    if (!cJSON_AddStringToObject(data, "ip", ip) ||
        !cJSON_AddNumberToObject(data, "port", port) ||
        !cJSON_AddBoolToObject(data, "lan", lan) ||
        !cJSON_AddBoolToObject(data, "from_stun", !lan && !sync) ||
        !cJSON_AddBoolToObject(data, "sync", sync)) {
        cJSON_Delete(data);
        return false;
    }
    return action(ws, "candex", peer, attempt, data);
}

const char *native_negotiate(const OnlineSession *session, const OnlineComputer *peer,
                             struct sockaddr_in local, const struct sockaddr_in6 *local6, int media, WebSocket *connection, char *config, size_t size,
                             void (*status)(const char *))
{
    WebSocket ws = {0};
    const char *error = "Could not open Parsec signaling.";
    bool offered = false, answered = false, synced = false;
    char attempt[54], ours_user[9], ours_password[33], fingerprint[65], aes[73];
    char their_user[129], their_password[129], their_key[129];
    char candidates[8][64];
    unsigned usable_ipv6 = 0;
    char kinds[8];
    unsigned count = 0, cipher = 256;
    struct sockaddr_in mapped = {0};
    status("Checking the Switch's UDP route...");
    if (!public_candidate(media, "stun.l.google.com", "19302", &mapped) && nx_running())
        public_candidate(media, "stun.cloudflare.com", "3478", &mapped);
    frame_log("Switch public IPv4 candidate: %s", mapped.sin_port ? "available" : "unavailable");
    status("Opening Parsec signaling...");
    if (!nx_running() || !ws_open(&ws, session->token))
        goto done;
    unsigned words[6];
    randomGet(words, sizeof(words));
    snprintf(attempt, sizeof(attempt), "%08x-%08x-%08x-%08x-%08x-%08x",
             words[0], words[1], words[2], words[3], words[4], words[5]);
    random_ice(ours_user, 8);
    random_ice(ours_password, 32);
    random_hex(fingerprint, 32);
    random_hex(aes, 36);
    cJSON *data = new_data();
    cJSON *creds = cJSON_AddObjectToObject(data, "creds");
    if (!cJSON_AddNumberToObject(data, "mode", 1) ||
        !cJSON_AddStringToObject(creds, "ice_ufrag", ours_user) ||
        !cJSON_AddStringToObject(creds, "ice_pwd", ours_password) ||
        !cJSON_AddStringToObject(creds, "fingerprint", fingerprint) ||
        !cJSON_AddStringToObject(creds, "aes256", aes)) {
        cJSON_Delete(data);
        goto done;
    }
    if (!action(&ws, "offer", peer, attempt, data))
        goto done;
    offered = true;
    status("Offer sent. Waiting for host approval...");
    double deadline = nx_time() + 40000;
    char text[16384];
    bool settling = false;
    struct in_addr reflexive_ip = {0};
    uint16_t reflexive_port = 0;
    unsigned ipv6_only = 0;
    while (ws_read(&ws, text, sizeof(text), deadline)) {
        cJSON *message = cJSON_Parse(text);
        online_clear(text, strlen(text));
        const char *verb = field(message, "action");
        const cJSON *payload = cJSON_GetObjectItemCaseSensitive(message, "payload");
        const cJSON *body = cJSON_GetObjectItemCaseSensitive(payload, "data");
        bool ours = !strcmp(field(payload, "attempt_id"), attempt);
        if (!strcmp(verb, "close")) {
            error = "Parsec closed the signaling connection.";
            cJSON_Delete(message);
            goto done;
        }
        if (ours && !strcmp(verb, "answer_relay") && !answered) {
            const cJSON *reply = cJSON_GetObjectItemCaseSensitive(body, "creds");
            if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "approved"))) {
                error = "The host declined the connection.";
                cJSON_Delete(message);
                goto done;
            }
            const char *media_key = field(reply, "aes256");
            if (!*media_key) {
                cipher = 128;
                media_key = field(reply, "fingerprint");
            }
            bool valid_key = copy_media_key(their_key, media_key, cipher);
            frame_log("Host media cipher: AES-%u | credential length=%zu | valid prefix=%s",
                      cipher, strlen(media_key), valid_key ? "yes" : "no");
            answered = valid_key && copy_field(their_user, reply, "ice_ufrag") &&
                       copy_field(their_password, reply, "ice_pwd");
            cJSON_Delete(message);
            if (!answered) {
                error = "The host reply had missing or invalid media credentials.";
                goto done;
            }
            status("Host approved. Exchanging UDP addresses...");
            char lan[INET_ADDRSTRLEN], public4[INET_ADDRSTRLEN], lan6[INET6_ADDRSTRLEN];
            if (!inet_ntop(AF_INET, &local.sin_addr, lan, sizeof(lan)) ||
                !candidate(&ws, peer, attempt, lan, ntohs(local.sin_port), true, false) ||
                (local6 && (!inet_ntop(AF_INET6, &local6->sin6_addr, lan6, sizeof(lan6)) ||
                            !candidate(&ws, peer, attempt, lan6, ntohs(local6->sin6_port), true, false))) ||
                (mapped.sin_port &&
                 (!inet_ntop(AF_INET, &mapped.sin_addr, public4, sizeof(public4)) ||
                  !candidate(&ws, peer, attempt, public4, ntohs(mapped.sin_port), false, false)))) {
                error = "Could not send the Switch's UDP addresses.";
                goto done;
            }
        } else if (ours && !strcmp(verb, "candex_relay")) {
            if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "sync"))) {
                synced = true;
            } else if (count < 8) {
                struct in_addr address;
                const char *ip = field(body, "ip");
                const cJSON *port = cJSON_GetObjectItemCaseSensitive(body, "port");
                bool ipv4 = inet_pton(AF_INET, ip, &address) == 1;
                bool ipv6_global = false;
                struct in6_addr ipv6;
                if (!ipv4) {
                    if (inet_pton(AF_INET6, ip, &ipv6) == 1) {
                        if (IN6_IS_ADDR_V4MAPPED(&ipv6)) {
                            memcpy(&address, &ipv6.s6_addr[12], sizeof(address));
                            ipv4 = true;
                        } else {
                            ++ipv6_only;
                            ipv6_global = local6 && (ipv6.s6_addr[0] & 0xe0) == 0x20;
                        }
                    }
                }
                if (((ipv4 && address.s_addr) || ipv6_global) && cJSON_IsNumber(port) &&
                    port->valueint > 0 && port->valueint <= 65535) {
                    char formatted[INET6_ADDRSTRLEN], endpoint[64];
                    if (ipv6_global) {
                        inet_ntop(AF_INET6, &ipv6, formatted, sizeof(formatted));
                        snprintf(endpoint, sizeof(endpoint), "[%.45s]:%d", formatted, port->valueint);
                    } else {
                        inet_ntop(AF_INET, &address, formatted, sizeof(formatted));
                        snprintf(endpoint, sizeof(endpoint), "%.15s:%d", formatted, port->valueint);
                    }
                    bool duplicate = false;
                    for (unsigned i = 0; i < count; ++i)
                        duplicate |= !strcmp(endpoint, candidates[i]);
                    if (!duplicate) {
                        bool lan = ipv6_global || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "lan"));
                        bool reflexive = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "from_stun"));
                        kinds[count] = lan ? 'l' : reflexive ? 'r' : 'w';
                        if (ipv4 && !lan && reflexive && !reflexive_port) {
                            reflexive_ip = address;
                            reflexive_port = (uint16_t)port->valueint;
                        }
                        usable_ipv6 += ipv6_global;
                        frame_log("Host IPv%u candidate received (%s)", ipv6_global ? 6U : 4U,
                                  lan ? "LAN" : reflexive ? "STUN mapped" : "WAN");
                        strcpy(candidates[count++], endpoint);
                    }
                }
            }
            cJSON_Delete(message);
        } else {
            cJSON_Delete(message);
        }
        if (answered && synced && count && !settling) {
            // Keep late candidates that arrive just after the sync marker.
            double grace = nx_time() + 350.0;
            if (deadline > grace)
                deadline = grace;
            settling = true;
        } else if (answered && count && deadline > nx_time() + 5000) {
            deadline = nx_time() + 5000;
        }
    }
    frame_log("Host candidate families: IPv4 usable=%u IPv6 seen=%u usable=%u",
              count - usable_ipv6, ipv6_only, usable_ipv6);
    if (!answered || !count) {
        error = answered ? "Host approved, but sent no usable UDP address."
                         : "No approved host answer arrived.";
        goto done;
    }
    if (reflexive_port && nx_running()) {
        unsigned char probe[512], random[20];
        randomGet(random, sizeof(random));
        size_t length = nx_make_mapping_probe(probe, sizeof(probe), ours_user, their_user,
                                              their_password, random);
        if (length) {
            int sent = nx_send(probe, length, (const unsigned char *)&reflexive_ip,
                               reflexive_port, true, false);
            frame_log("Pre-ready IPv4 mapping probe: %s", sent == 0 ? "submitted" : "unavailable");
        }
    }
    if (!candidate(&ws, peer, attempt, "0.0.0.0", 0, false, true)) {
        error = "Could not send UDP readiness to the host.";
        goto done;
    }
    frame_log("Host candidate exchange: count=%u sync=%s", count, synced ? "yes" : "no");
    size_t used = 0;
    for (unsigned i = 0; i < count; ++i) {
        int written = snprintf(config + used, size - used, "%s%s%s", i ? "," : "",
                               kinds[i] == 'r' ? "r@" : kinds[i] == 'w' ? "w@" : "", candidates[i]);
        if (written < 0 || (size_t)written >= size - used)
            goto done;
        used += written;
    }
    int written = snprintf(config + used, size - used, " %s %s %s %s %u %s",
                           ours_user, ours_password, their_user, their_password, cipher, their_key);
    if (written >= 0 && (size_t)written < size - used)
        error = NULL;
done:
    if (error && offered)
        action(&ws, "offer_cancel", peer, attempt, NULL);
    if (error)
        ws_close(&ws);
    else
        *connection = ws;
    online_clear(ours_password, sizeof(ours_password));
    online_clear(their_password, sizeof(their_password));
    online_clear(their_key, sizeof(their_key));
    online_clear(aes, sizeof(aes));
    return error;
}
