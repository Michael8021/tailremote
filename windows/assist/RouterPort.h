#pragma once
/* Asks the home router (UPnP) to let the media port in, so that a viewer behind any network can
 * reach it. Plain C and sockets, because the tests run it on Linux against a real UPnP daemon. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_router {
    char ip[16];
    char local_ip[16];    /* This computer, as the router sees it. */
    char external_ip[16];
    char path[256];
    char service[96];
    uint16_t http_port;
} tr_router_t;

/* Finds the router at this address. Takes up to about two seconds. Returns 0 on success. */
int tr_router_find(const char *gateway_ip4, tr_router_t *out);

/* Returns 0, or the router's error code, or -1. The entry must expire by itself, in case this
 * program never gets to remove it; a router that only keeps permanent ones is left alone (725). */
int tr_router_open_port(const tr_router_t *router, uint16_t internal_port, uint16_t external_port, unsigned lease_seconds);
int tr_router_close_port(const tr_router_t *router, uint16_t external_port);

#ifdef __cplusplus
}
#endif
