#include "RouterPort.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define close_sock closesocket
#define strncasecmp _strnicmp
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define INVALID_SOCKET (-1)
#define close_sock close
#endif

#define IO_TIMEOUT_MS 2000
#define REPLY_TIMEOUT_S 5 /* For a reply that comes in small pieces. */
#define MAX_REPLY (64u * 1024u)

static int wait_sock(sock_t s, int for_write, int ms)
{
    fd_set set;
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    FD_ZERO(&set);
#if !defined(_WIN32)
    if (s >= FD_SETSIZE) return 0;
#endif
    FD_SET(s, &set);
    return select((int)s + 1, for_write ? NULL : &set, for_write ? &set : NULL, NULL, &tv) > 0;
}

static void set_blocking(sock_t s, int blocking)
{
#if defined(_WIN32)
    u_long on = !blocking;
    ioctlsocket(s, FIONBIO, &on);
#else
    (void)s;
    (void)blocking;
#endif
}

static int address_of(const char *ip, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    return inet_pton(AF_INET, ip, &out->sin_addr) == 1 ? 0 : -1;
}

/* One HTTP exchange with the router and nobody else. Returns the status, or -1. */
static int http(const char *ip, uint16_t port, const char *request, char *reply, size_t cap)
{
    struct sockaddr_in to;
    if (address_of(ip, port, &to) != 0) return -1;
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;
    int status = -1;
    size_t have = 0;
    const size_t len = strlen(request);
#if defined(_WIN32)
    set_blocking(s, 0);
    int up = connect(s, (struct sockaddr *)&to, sizeof(to)) == 0 ||
             (WSAGetLastError() == WSAEWOULDBLOCK && wait_sock(s, 1, IO_TIMEOUT_MS));
    set_blocking(s, 1);
#else
    struct timeval tv = { IO_TIMEOUT_MS / 1000, 0 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); /* Also bounds connect(). */
    set_blocking(s, 1);
    int up = connect(s, (struct sockaddr *)&to, sizeof(to)) == 0;
#endif
#if defined(SO_NOSIGPIPE)
    const int on = 1; /* Otherwise a router that hangs up early ends the whole program. */
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    const time_t until = time(NULL) + REPLY_TIMEOUT_S;
    if (up && send(s, request, (int)len, 0) == (int)len) {
        /* Until the router closes the connection, as asked, or falls silent. */
        while (have + 1 < cap && time(NULL) < until && wait_sock(s, 0, IO_TIMEOUT_MS)) {
            int n = (int)recv(s, reply + have, (int)(cap - 1 - have), 0);
            if (n <= 0) break;
            have += (size_t)n;
            reply[have] = 0;
            if (strstr(reply, "</root>") || strstr(reply, "Envelope>\r\n\r\n")) break;
        }
        if (have > 12 && strncmp(reply, "HTTP/1.", 7) == 0) status = atoi(reply + 9);
    }
    reply[have] = 0;
    close_sock(s);
    return status;
}

/* Copies the text of the first <tag> between from and end. Some routers write the type of a value
 * into its tag: <tag dt:dt="string">. */
static int element(const char *from, const char *end, const char *tag, char *out, size_t cap)
{
    char open[64];
    const size_t n = (size_t)snprintf(open, sizeof(open), "<%s", tag);
    const char *a = from;
    do {
        a = strstr(a, open);
        if (!a || (end && a >= end)) return -1;
        a += n;
    } while (*a != '>' && !strchr(" \t\r\n", *a)); /* Another tag that starts the same. */
    a = strchr(a, '>');
    if (!a || a[-1] == '/') return -1;
    a++;
    const char *b = strchr(a, '<');
    if (!b) return -1;
    while (a < b && (unsigned char)*a <= ' ') a++;
    while (b > a && (unsigned char)b[-1] <= ' ') b--;
    if (a == b || (size_t)(b - a) >= cap) return -1;
    /* It goes back into a request line and into XML. */
    for (const char *p = a; p < b; p++) if ((unsigned char)*p <= ' ' || strchr("\"'<>&", *p)) return -1;
    memcpy(out, a, (size_t)(b - a));
    out[b - a] = 0;
    return 0;
}

/* Splits http://<ip>[:port]/path; only the router's own address counts. */
static int parse_url(const char *url, const char *ip, uint16_t *port, char *path, size_t cap)
{
    if (strncasecmp(url, "http://", 7) != 0) return -1;
    url += 7;
    size_t n = strlen(ip);
    if (strncmp(url, ip, n) != 0) return -1;
    url += n;
    long number = 80;
    if (*url == ':') number = strtol(url + 1, (char **)&url, 10);
    if (number <= 0 || number > 65535 || (*url != '/' && *url != 0)) return -1;
    *port = (uint16_t)number;
    return snprintf(path, cap, "%s", *url ? url : "/") < (int)cap ? 0 : -1;
}

static int soap(const tr_router_t *r, const char *action, const char *arguments, char *reply)
{
    char body[1024], request[2048];
    int n = snprintf(body, sizeof(body),
        "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>\r\n",
        action, r->service, arguments, action);
    if (n < 0 || (size_t)n >= sizeof(body)) return -1;
    int m = snprintf(request, sizeof(request),
        "POST %s HTTP/1.1\r\nHost: %s:%u\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"%s#%s\"\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
        r->path, r->ip, r->http_port, r->service, action, n, body);
    if (m < 0 || (size_t)m >= sizeof(request)) return -1;
    int status = http(r->ip, r->http_port, request, reply, MAX_REPLY);
    if (status == 200) return 0;
    char code[8];
    return status > 0 && element(reply, NULL, "errorCode", code, sizeof(code)) == 0 ? atoi(code) : -1;
}

static int describe(tr_router_t *r, const char *location, char *reply)
{
    char path[256], request[512];
    if (parse_url(location, r->ip, &r->http_port, path, sizeof(path)) != 0) return -1;
    snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n\r\n", path, r->ip, r->http_port);
    if (http(r->ip, r->http_port, request, reply, MAX_REPLY) != 200) return -1;
    for (const char *s = reply; (s = strstr(s, "<service>")) != NULL; s++) {
        const char *end = strstr(s, "</service>");
        char control[256];
        if (!end) return -1;
        if (element(s, end, "serviceType", r->service, sizeof(r->service)) != 0 ||
            (!strstr(r->service, ":WANIPConnection:") && !strstr(r->service, ":WANPPPConnection:")) ||
            element(s, end, "controlURL", control, sizeof(control)) != 0) continue;
        if (parse_url(control, r->ip, &r->http_port, r->path, sizeof(r->path)) == 0) return 0;
        return strstr(control, "://") ? -1
            : snprintf(r->path, sizeof(r->path), "%s%s", control[0] == '/' ? "" : "/", control) < (int)sizeof(r->path) ? 0 : -1;
    }
    return -1;
}

static const char *next_line(const char *line)
{
    const char *end = strstr(line, "\r\n");
    return end ? end + 2 : NULL;
}

/* Where the router describes itself, from its answer to a search. */
static int find_location(const char *answer, char *out, size_t cap)
{
    for (const char *line = answer; line; line = next_line(line)) {
        if (strncasecmp(line, "LOCATION:", 9) != 0) continue;
        const char *url = line + 9;
        while (*url == ' ') url++;
        const size_t len = strcspn(url, "\r\n ");
        if (len >= cap) return -1;
        memcpy(out, url, len);
        out[len] = 0;
        return 0;
    }
    return -1;
}

int tr_router_find(const char *gateway_ip4, tr_router_t *out)
{
    static const char *const kinds[] = { "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                         "urn:schemas-upnp-org:device:InternetGatewayDevice:2" };
    struct sockaddr_in router, group, me;
    memset(out, 0, sizeof(*out));
    if (address_of(gateway_ip4, 1900, &router) != 0 || address_of("239.255.255.250", 1900, &group) != 0) return -1;
    snprintf(out->ip, sizeof(out->ip), "%s", gateway_ip4);

    /* Which of this computer's addresses faces the router. */
    socklen_t me_len = sizeof(me);
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return -1;
    int ok = connect(s, (struct sockaddr *)&router, sizeof(router)) == 0 && getsockname(s, (struct sockaddr *)&me, &me_len) == 0;
    close_sock(s);
    if (!ok || !inet_ntop(AF_INET, &me.sin_addr, out->local_ip, sizeof(out->local_ip))) return -1;

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return -1;
    char *reply = malloc(MAX_REPLY);
    int found = -1;
    me.sin_port = 0;
    if (reply && bind(s, (struct sockaddr *)&me, sizeof(me)) == 0) {
        for (int attempt = 0; attempt < 2 && found != 0; attempt++) {
            for (size_t i = 0; i < 2; i++) {
                char ask[256];
                int n = snprintf(ask, sizeof(ask), "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                                 "MAN: \"ssdp:discover\"\r\nMX: 1\r\nST: %s\r\n\r\n", kinds[i]);
                (void)sendto(s, ask, n, 0, (struct sockaddr *)&group, sizeof(group));
                (void)sendto(s, ask, n, 0, (struct sockaddr *)&router, sizeof(router));
            }
            while (found != 0 && wait_sock(s, 0, 1000)) {
                struct sockaddr_in from;
                socklen_t from_len = sizeof(from);
                char answer[1500];
                int n = (int)recvfrom(s, answer, sizeof(answer) - 1, 0, (struct sockaddr *)&from, &from_len);
                if (n <= 0) break;
                /* Any other device on the network could pose as the router. */
                if (from.sin_addr.s_addr != router.sin_addr.s_addr) continue;
                answer[n] = 0;
                char location[300];
                if (find_location(answer, location, sizeof(location)) == 0) found = describe(out, location, reply);
            }
        }
    }
    close_sock(s);
    if (found == 0) {
        struct in_addr external;
        found = soap(out, "GetExternalIPAddress", "", reply) == 0 &&
                element(reply, NULL, "NewExternalIPAddress", out->external_ip, sizeof(out->external_ip)) == 0 &&
                inet_pton(AF_INET, out->external_ip, &external) == 1 ? 0 : -1;
    }
    free(reply);
    return found;
}

static int act(const tr_router_t *r, const char *action, const char *arguments)
{
    char *reply = malloc(MAX_REPLY);
    int rc = reply ? soap(r, action, arguments, reply) : -1;
    free(reply);
    return rc;
}

int tr_router_open_port(const tr_router_t *r, uint16_t internal_port, uint16_t external_port, unsigned lease_seconds)
{
    char arguments[640];
    snprintf(arguments, sizeof(arguments),
        "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>"
        "<NewInternalPort>%u</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
        "<NewPortMappingDescription>TailRemote Assist</NewPortMappingDescription><NewLeaseDuration>%u</NewLeaseDuration>",
        external_port, internal_port, r->local_ip, lease_seconds);
    return act(r, "AddPortMapping", arguments);
}

int tr_router_close_port(const tr_router_t *r, uint16_t external_port)
{
    char arguments[256];
    snprintf(arguments, sizeof(arguments),
        "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>", external_port);
    return act(r, "DeletePortMapping", arguments);
}
