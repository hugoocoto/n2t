#ifndef N2T_SESSION_H
#define N2T_SESSION_H

#include "n2t_scene.h"

typedef struct n2t_attachment {
    uint32_t attached_client_id, surface_id; /* Zero surface_id for membership. */
    uint8_t role;
    bool read_only;
    n2t_resize_event viewport;
    uint64_t last_acked_seq;
    uint32_t max_in_flight;
    struct n2t_attachment *next;
} n2t_attachment;

typedef struct n2t_session_store n2t_session_store;
typedef struct n2t_session {
    uint32_t session_id, root_surface_id;
    char *name;
    bool default_read_only, managed;
    uint8_t resize_policy;
    uint32_t fixed_w, fixed_h;
    struct n2t_member *surfaces;
    n2t_attachment *attachments;
    n2t_session_store *store;
    struct n2t_session *next;
} n2t_session;

struct n2t_session_store {
    /* 64-bit counters let exhaustion be represented without ID reuse. */
    uint64_t next_session_id, next_surface_id;
    n2t_session *sessions;
};

/* A zero-initialized store is ready to use. It owns sessions and surfaces.
 * Borrowed object pointers remain stable until removal or destruction. */
void n2t_session_store_destroy(n2t_session_store *);
int n2t_session_store_create(n2t_session_store *, const char *name, n2t_session **out);
n2t_session *n2t_session_find_by_id(const n2t_session_store *, uint32_t id);
n2t_session *n2t_session_find_by_name(const n2t_session_store *, const char *name);
/* Legacy list excludes managed rooms. Returns the visible count with borrowed names. */
size_t n2t_session_store_list(const n2t_session_store *, n2t_session_info *out, size_t capacity);
int n2t_session_destroy(n2t_session_store *, uint32_t id);
int n2t_session_add_surface(n2t_session *, uint32_t owner, const n2t_surface_create *,
                            n2t_surface **out);
n2t_surface *n2t_session_find_surface(const n2t_session *, uint32_t id);
size_t n2t_session_surface_ids(const n2t_session *, uint32_t *out, size_t capacity);
int n2t_session_remove_surface(n2t_session *, uint32_t id);

int n2t_session_set_policy(n2t_session *, const n2t_share_policy *, uint32_t w, uint32_t h);
int n2t_session_attach_client(n2t_session *, uint32_t client, uint8_t role, bool read_only);
int n2t_session_attach_surface(n2t_session *, uint32_t client, uint32_t surface_id);
n2t_attachment *n2t_session_attachment(const n2t_session *, uint32_t client, uint32_t surface_id);
/* Zero surface_id detaches the client from the session and all its surfaces. */
int n2t_session_detach_client(n2t_session *, uint32_t client, uint32_t surface_id);
int n2t_attachment_resize(n2t_attachment *, const n2t_resize_event *);
int n2t_attachment_ack(n2t_attachment *, const n2t_frame_ack *);
const n2t_resize_event *n2t_session_vote(const n2t_session *, const n2t_attachment *);
/* Only writable non-plugin, non-spectator attachments contribute.
 * Surface viewport overrides membership viewport. Active falls back to the
 * newest configured attachment, then surface geometry. MIN takes component
 * minima. FIXED_SCALED keeps the surface scale and uses the fixed pixel size. */
int n2t_session_effective_viewport(const n2t_session *, uint32_t surface_id,
                                   uint32_t active_client, n2t_resize_event *out);

#endif
