#ifndef N2T_SHARING_H
#define N2T_SHARING_H

#include "n2t_proto.h"

/* One state per session. IDs are nonzero. Status returns are 0 or negative
 * errno. Optional synchronous callbacks borrow payloads and must not mutate
 * the state. Route focus to the surface owner and presence to recipient. */
typedef struct n2t_sharing_state {
    struct n2t_sharing_client *clients;
    struct n2t_sharing_surface *surfaces;
    n2t_clipboard_data clipboard;
    void *context;
    void (*on_focus)(void *context, uint32_t surface_id, const n2t_focus_event *event);
    void (*on_presence)(void *context, uint32_t surface_id, uint32_t recipient,
                        const n2t_cursor_presence *event);
} n2t_sharing_state;

void n2t_sharing_init(n2t_sharing_state *state);
void n2t_sharing_free(n2t_sharing_state *state);

/* Register a viewer/spectator or update its permissions. Grant clipboard
 * reads explicitly, independently of write access. */
int n2t_sharing_set_client(n2t_sharing_state *state, uint32_t client_id,
                           enum n2t_client_role role, int read_only, int clipboard_read);
void n2t_sharing_remove_client(n2t_sharing_state *state, uint32_t client_id);
int n2t_sharing_set_surface_read_only(n2t_sharing_state *state, uint32_t surface_id,
                                      int read_only);
void n2t_sharing_remove_surface(n2t_sharing_state *state, uint32_t surface_id);
int n2t_sharing_attach(n2t_sharing_state *state, uint32_t surface_id, uint32_t client_id);
void n2t_sharing_detach(n2t_sharing_state *state, uint32_t surface_id, uint32_t client_id);

int n2t_sharing_can_send_input(const n2t_sharing_state *state, uint32_t surface_id,
                               uint32_t client_id);
int n2t_sharing_can_read_clipboard(const n2t_sharing_state *state, uint32_t surface_id,
                                   uint32_t client_id);
int n2t_sharing_can_push_clipboard(const n2t_sharing_state *state, uint32_t surface_id,
                                   uint32_t client_id);
int n2t_sharing_clipboard_set(n2t_sharing_state *state, uint32_t surface_id,
                              uint32_t client_id, const n2t_clipboard_set *msg);
/* Exact MIME match. The reply borrows storage until the next successful SET or free. */
int n2t_sharing_clipboard_get(const n2t_sharing_state *state, uint32_t surface_id,
                              uint32_t client_id, const n2t_clipboard_get *msg,
                              n2t_clipboard_data *reply);

/* Spectators cannot gain focus (-EACCES). Becoming a spectator releases focus.
 * Gaining focus implicitly releases the previous surface. Stale losses are
 * ignored. Queries return zero for no focus. For N2T_RESIZE_POLICY_ACTIVE_CLIENT
 * the most recently focused remaining viewer wins. */
int n2t_sharing_set_focus(n2t_sharing_state *state, uint32_t surface_id,
                          uint32_t client_id, int focused);
uint32_t n2t_sharing_focused_surface(const n2t_sharing_state *state, uint32_t client_id);
uint32_t n2t_sharing_active_viewer(const n2t_sharing_state *state, uint32_t surface_id);

/* Presence is independent of permission to inject input into the plugin.
 * The surface ID is the wire header target. Pass visible=0 on pointer leave. */
int n2t_sharing_update_presence(n2t_sharing_state *state, uint32_t surface_id,
                                uint32_t client_id, float x, float y,
                                uint32_t color, int visible);
const n2t_cursor_presence *n2t_sharing_get_presence(const n2t_sharing_state *state,
                                                    uint32_t surface_id, uint32_t client_id);

#endif
