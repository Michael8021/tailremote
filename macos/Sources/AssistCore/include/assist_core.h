#pragma once
// Being helped with a connection code. The work is done by windows/assist, which both systems share;
// this is the part of it that the Mac app needs.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct tailrtc_s;
typedef struct tr_assist tr_assist_t;
typedef struct tr_assist_link tr_assist_link_t;

typedef enum {
    TR_ASSIST_IDLE, TR_ASSIST_CONNECTING, TR_ASSIST_CODE, TR_ASSIST_STARTING, TR_ASSIST_ACTIVE, TR_ASSIST_OFFLINE, TR_ASSIST_FAILED
} tr_assist_state_t;

// Called on other threads; must not wait or call back.
typedef struct {
    void *user;
    void (*changed)(void *user);
    // A host for one session: loopback only, open to whoever has the token. Answer with tr_assist_host_ready().
    void (*start_host)(void *user, uint64_t run, const char *token);
    void (*stop_host)(void *user, uint64_t run);
} tr_assist_callbacks_t;

// The relay this build uses, or NULL: the feature is then absent.
const char *tr_assist_server(void);
// Only the one it was built with, or NULL: what comes from there replaces the app.
const char *tr_assist_update_server(void);
tr_assist_t *tr_assist_create(const char *server, const char *device_name, tr_assist_callbacks_t callbacks);
// Ends a session. Waits up to about two seconds to tell the relay.
void tr_assist_destroy(tr_assist_t *assist);

// Call it all the time while the code can be seen: it ends soon after.
tr_assist_state_t tr_assist_read(tr_assist_t *assist, char code[8]);
void tr_assist_start(tr_assist_t *assist);
void tr_assist_stop(tr_assist_t *assist);

// `run` is the one from start_host(). What comes too late is ignored. Port 0: it could not start.
void tr_assist_host_ready(tr_assist_t *assist, uint64_t run, uint16_t port);
void tr_assist_host_watched(tr_assist_t *assist, uint64_t run, bool watched);

// See windows/assist/SessionLink.h. NULL once the run is over.
tr_assist_link_t *tr_assist_link_open(tr_assist_t *assist, uint64_t run);
void tr_assist_link_prepare(tr_assist_link_t *link, struct tailrtc_s *rtc);
// Rewrites the answer in place. False: it does not fit.
bool tr_assist_link_complete(tr_assist_link_t *link, struct tailrtc_s *rtc, char *answer, size_t capacity, const char *offer);
void tr_assist_link_receive(tr_assist_link_t *link, const uint8_t *data, size_t size);
void tr_assist_link_stop(tr_assist_link_t *link);
void tr_assist_link_destroy(tr_assist_link_t *link);

#ifdef __cplusplus
}
#endif
