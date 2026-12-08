#include "online.h"
#include "cJSON.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RESPONSE_LIMIT (256 * 1024)

typedef struct {
    char *data;
    size_t used;
} Response;

void online_clear(void *buffer, size_t length)
{
    volatile unsigned char *bytes = buffer;
    while (length--)
        *bytes++ = 0;
}

static size_t collect(char *bytes, size_t size, size_t count, void *context)
{
    Response *response = context;
    if (size && count > (RESPONSE_LIMIT - response->used) / size)
        return 0;
    size_t length = size * count;
    memcpy(response->data + response->used, bytes, length);
    response->used += length;
    response->data[response->used] = 0;
    return length;
}

static int request(const char *path, const char *method, const char *token,
                   const char *payload, cJSON **output)
{
    char url[128], authorization[sizeof(((OnlineSession *)0)->token) + 24] = {0};
    snprintf(url, sizeof(url), "https://kessel-api.parsec.app%s", path);
    CURL *curl = curl_easy_init();
    Response response = {.data = calloc(RESPONSE_LIMIT + 1, 1)};
    struct curl_slist *headers = NULL;
    int result = -1;
    if (!curl || !response.data)
        goto cleanup;
    headers = curl_slist_append(NULL, "Content-Type: application/json");
    if (!headers)
        goto cleanup;
    if (token) {
        snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s", token);
        struct curl_slist *extended = curl_slist_append(headers, authorization);
        if (!extended)
            goto cleanup;
        headers = extended;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    if (payload)
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
    CURLcode error = curl_easy_perform(curl);
    long status;
    if (error != CURLE_OK) {
        result = -(100 + (int)error);
    } else if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK) {
        result = (int)status;
        if (output && status >= 200 && status < 300)
            *output = cJSON_ParseWithLengthOpts(response.data, response.used + 1, NULL, 1);
    }
cleanup:
    for (struct curl_slist *header = headers; header; header = header->next)
        online_clear(header->data, strlen(header->data));
    curl_slist_free_all(headers);
    if (curl)
        curl_easy_cleanup(curl);
    online_clear(authorization, sizeof(authorization));
    if (response.data)
        online_clear(response.data, response.used);
    free(response.data);
    return result;
}

int online_login(OnlineSession *session, const char *email, const char *password, const char *code)
{
    const char *scopes[] = {"ws.client", "api.writer"};
    cJSON *body = cJSON_CreateObject();
    cJSON *items = cJSON_CreateStringArray(scopes, 2);
    char *payload = NULL;
    cJSON *reply = NULL;
    int status = -1;
    if (!items || !cJSON_AddItemToObject(body, "session_scopes", items)) {
        cJSON_Delete(items);
        goto cleanup;
    }
    if (!cJSON_AddStringToObject(body, "email", email) ||
        !cJSON_AddStringToObject(body, "password", password) ||
        (*code && !cJSON_AddStringToObject(body, "tfa", code)))
        goto cleanup;
    payload = cJSON_PrintUnformatted(body);
    if (!payload)
        goto cleanup;
    status = request("/v2/auth", "POST", NULL, payload, &reply);
    if (status != 200 && status != 201)
        goto cleanup;
    const char *token = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "session_id"));
    if (!token || !*token || strlen(token) >= sizeof(session->token) ||
        strpbrk(token, "\r\n")) {
        status = -2;
        goto cleanup;
    }
    strcpy(session->token, token);
    status = 0;
cleanup:
    for (cJSON *item = body ? body->child : NULL; item; item = item->next)
        if (cJSON_IsString(item))
            online_clear(item->valuestring, strlen(item->valuestring));
    cJSON_Delete(body);
    if (payload)
        online_clear(payload, strlen(payload));
    cJSON_free(payload);
    char *received = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "session_id"));
    if (received)
        online_clear(received, strlen(received));
    cJSON_Delete(reply);
    return status;
}

int online_list(const OnlineSession *session, OnlineComputer *computers, size_t capacity, size_t *count)
{
    *count = 0;
    cJSON *reply = NULL;
    int status = request("/v2/hosts?mode=desktop", "GET", session->token, NULL, &reply);
    if (status != 200)
        goto done;
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(reply, "data");
    if (cJSON_IsObject(list))
        list = cJSON_GetObjectItemCaseSensitive(list, "hosts");
    if (!cJSON_IsArray(list))
        list = cJSON_GetObjectItemCaseSensitive(reply, "hosts");
    if (!cJSON_IsArray(list) && cJSON_IsArray(reply))
        list = reply;
    status = -2;
    if (!cJSON_IsArray(list))
        goto done;
    const cJSON *item;
    cJSON_ArrayForEach(item, list) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
        if (!name)
            name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "computer_name"));
        if (!name || !*name)
            continue;
        if (*count == capacity)
            break;
        OnlineComputer *computer = &computers[(*count)++];
        memset(computer, 0, sizeof(*computer));
        const char *peer = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "peer_id"));
        if (!peer)
            peer = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "host_peer_id"));
        if (peer && *peer && strlen(peer) < sizeof(computer->peer) &&
            strspn(peer, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(peer))
            strcpy(computer->peer, peer);
        const char *secret = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "secret"));
        if (secret && strlen(secret) < sizeof(computer->secret))
            strcpy(computer->secret, secret);
        char *out = computer->name;
        size_t i = 0;
        for (; name[i] && i < sizeof(computers[0].name) - 1; ++i) {
            unsigned char c = name[i];
            out[i] = c >= 32 && c <= 126 ? c : '?';
        }
        out[i] = 0;
    }
    if (*count || cJSON_GetArraySize(list) == 0)
        status = 0;
done:
    cJSON_Delete(reply);
    return status;
}

int online_logout(OnlineSession *session)
{
    int status = request("/auth/sessions", "DELETE", session->token, NULL, NULL);
    online_clear(session, sizeof(*session));
    return status;
}
