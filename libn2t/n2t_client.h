#ifndef N2T_CLIENT_H
#define N2T_CLIENT_H

#ifdef __cplusplus
extern "C" {
#endif

#include "n2t_crypto.h"
#include "n2t_draw.h"
#include "n2t_management.h"
#include "n2t_transport.h"
#include <stdbool.h>

typedef struct n2t_client n2t_client;

typedef struct {
    const n2t_keypair *local;
    const uint8_t *pin; /* required 32-byte server public key */
    const uint8_t *psk; /* optional 32-byte shared secret */
} n2t_client_crypto;

typedef struct {
    uint32_t client_id, max_payload_len;
    uint64_t caps;
    enum n2t_client_role role;
    uint16_t minor;
} n2t_client_info;

/* Constructors return NULL with errno. from_transport takes ownership on
 * success only. Pass NULL crypto for plaintext. Non-NULL requires TCP.
 * URI forms: unix:///path, tcp://host:port, ws://host:port/path,
 * ssh://host[/remote_cmd]. Only use trusted SSH commands and URIs.
 * Connection setup and handshake are synchronous (10s I/O deadlines).
 * Use one event loop per client. Destroy after any setup or I/O error. */
n2t_client *n2t_client_from_transport(n2t_transport *t);
n2t_client *n2t_client_connect_unix(const char *path);
n2t_client *n2t_client_connect_tcp(const char *host, uint16_t port,
                                   const n2t_client_crypto *crypto);
n2t_client *n2t_client_connect_ssh(const char *host, const char *remote_cmd);
n2t_client *n2t_client_connect_uri(const char *uri, const n2t_client_crypto *crypto);
void n2t_client_destroy(n2t_client *c);
int n2t_client_handshake(n2t_client *c, enum n2t_client_role role, uint64_t caps, const char *name);
const n2t_client_info *n2t_client_get_info(const n2t_client *c);
/* Cumulative headers and encoded payloads consumed by poll_frame. */
uint64_t n2t_client_received_bytes(const n2t_client *c);

/* Negative errno on failure. Timeouts in milliseconds, negative = infinite.
 * flush returns 0 when drained, -EAGAIN on timeout. step services both
 * directions until a frame is available (1) or timeout (0). Drain frames
 * with poll_frame after step. After a write fails with -EPIPE or -ECONNRESET,
 * successive steps can drain available complete frames before reporting the
 * saved error. flush reports it immediately. poll_frame returns 1 or 0
 * without doing I/O. Negotiated
 * Zstd DRAW_LIST frames are returned with original lengths and flags. Payload
 * borrows storage until next step/poll/destroy. Caller owns any returned fd
 * (-1 if absent). For external polling, watch write_fd only while want_write.
 * Destroy discards unsent data. */
int n2t_client_fd(const n2t_client *c);
int n2t_client_write_fd(const n2t_client *c);
bool n2t_client_want_write(const n2t_client *c);
int n2t_client_flush(n2t_client *c, int timeout_ms);
int n2t_client_step(n2t_client *c, int timeout_ms);
int n2t_client_poll_frame(n2t_client *c, n2t_header *header, const uint8_t **payload, size_t *len,
                          int *fd);

/* Offer N2T_MANAGEMENT_CAPS or a subset in handshake. Use increasing nonzero
 * request IDs. Missing capabilities return -ENOTSUP without sending. Up to
 * 64 requests may be pending. poll_frame checks reply correlation, nested
 * records and watch sequence. Decode its borrowed payload with this helper
 * or the corresponding generated codec. */
int n2t_client_decode_management(n2t_management_reply *out, const n2t_header *header,
                                 const uint8_t *payload, size_t len);
int n2t_client_catalog_list(n2t_client *c, const n2t_catalog_list *request);
int n2t_client_catalog_refresh(n2t_client *c, const n2t_catalog_refresh *request);
int n2t_client_session_launch(n2t_client *c, const n2t_session_launch *request);
int n2t_client_session_list_managed(n2t_client *c, const n2t_session_list_managed *request);
int n2t_client_session_capture(n2t_client *c, const n2t_session_capture *request);
int n2t_client_term_capture_reply(n2t_client *c, uint32_t surface, const n2t_term_capture_reply *reply);
int n2t_client_term_exit(n2t_client *c, uint32_t surface, const n2t_term_exit *status);
int n2t_client_session_watch(n2t_client *c, const n2t_session_watch *request);
int n2t_client_session_attach_managed(n2t_client *c, const n2t_session_attach_managed *request);
int n2t_client_session_renew(n2t_client *c, const n2t_session_renew *request);
int n2t_client_session_release(n2t_client *c, const n2t_session_release *request);
int n2t_client_session_rename(n2t_client *c, const n2t_session_rename *request);
int n2t_client_session_set_persist(n2t_client *c, const n2t_session_set_persist *request);
int n2t_client_session_stop(n2t_client *c, const n2t_session_stop *request);
int n2t_client_session_history_get(n2t_client *c, const n2t_session_history_get *request);
int n2t_client_session_continue(n2t_client *c, const n2t_session_continue *request);

/* Desktop managers share request IDs and reply correlation with management.
 * Use generated record codecs for stack, sources, layers and nodes. Input
 * carries an encoded native event body (desktop_scroll for wheel events). */
int n2t_client_desktop_output_size(n2t_client *c, const n2t_desktop_output_size *msg);
int n2t_client_desktop_set_layout(n2t_client *c, const n2t_desktop_set_layout *msg);
int n2t_client_desktop_place(n2t_client *c, const n2t_desktop_place *msg);
int n2t_client_desktop_set_focus(n2t_client *c, const n2t_desktop_set_focus *msg);
int n2t_client_desktop_clear_overlay(n2t_client *c, const n2t_desktop_clear_overlay *msg);
int n2t_client_desktop_input(n2t_client *c, const n2t_desktop_input *msg);

/* Requests queue copies and return 0 or negative errno. Read create/list
 * replies with poll_frame and n2t_decode_* to obtain assigned IDs and records.
 * Strings are NUL-terminated UTF-8. Binary fields use n2t_bytes. */
int n2t_client_ping(n2t_client *c, uint64_t nonce);
int n2t_client_session_create(n2t_client *c, const char *name);
int n2t_client_session_list(n2t_client *c);
int n2t_client_session_attach(n2t_client *c, uint32_t session, bool read_only);
int n2t_client_session_detach(n2t_client *c, uint32_t session);
int n2t_client_surface_create(n2t_client *c, uint32_t session, uint32_t width, uint32_t height,
                              float scale);
int n2t_client_surface_destroy(n2t_client *c, uint32_t surface);
int n2t_client_surface_attach(n2t_client *c, uint32_t surface);
int n2t_client_surface_detach(n2t_client *c, uint32_t surface);
int n2t_client_surface_title(n2t_client *c, uint32_t surface, const char *title);
int n2t_client_send_draw_list(n2t_client *c, uint32_t surface, n2t_draw_builder *builder);
/* Supply raw pixels and zero or one compression flag. Falls back to raw
 * when the codec wasn't negotiated or wouldn't reduce the payload. */
int n2t_client_send_raster_tile(n2t_client *c, uint32_t surface, const n2t_raster_tile *tile,
                                uint16_t compression_flags);
/* Each queued attachment holds a duplicate fd until its marker is sent
 * or the client is destroyed. Bound outstanding attachments when output
 * stalls. Keep the underlying storage intact through release. */
int n2t_client_send_shm_attach(n2t_client *c, uint32_t surface, const n2t_shm_attach *attach,
                               int fd);
int n2t_client_send_shm_damage(n2t_client *c, uint32_t surface, const n2t_shm_damage *damage);
int n2t_client_send_shm_release(n2t_client *c, uint32_t surface, uint32_t buffer_id);
int n2t_client_gpu_retired(n2t_client *c, uint32_t surface, uint32_t link_id);
int n2t_client_h264_failed(n2t_client *c, uint32_t surface, uint64_t seq, uint32_t width,
                           uint32_t height);
int n2t_client_frame_commit(n2t_client *c, uint32_t surface, uint64_t seq);
int n2t_client_frame_ack(n2t_client *c, uint32_t surface, uint64_t seq, uint32_t max_in_flight);

int n2t_client_send_keymap(n2t_client *c, uint32_t id, const n2t_keymap *map);
int n2t_client_send_key(n2t_client *c, uint32_t surface, const n2t_key_event *key);
int n2t_client_send_text(n2t_client *c, uint32_t surface, const char *text);
int n2t_client_send_pointer(n2t_client *c, uint32_t surface, const n2t_pointer_event *pointer);
int n2t_client_send_scroll(n2t_client *c, uint32_t surface, const n2t_scroll_event *scroll);
int n2t_client_send_resize(n2t_client *c, uint32_t surface, uint32_t width, uint32_t height,
                           float scale);
int n2t_client_send_focus(n2t_client *c, uint32_t surface, bool focused);
int n2t_client_clipboard_set(n2t_client *c, uint32_t surface, const char *mime, n2t_bytes data);
int n2t_client_clipboard_get(n2t_client *c, uint32_t surface, const char *mime);
int n2t_client_compose_embed(n2t_client *c, uint32_t parent, const n2t_compose_embed *embed);
int n2t_client_compose_remove(n2t_client *c, uint32_t parent, uint32_t child);
int n2t_client_set_share_policy(n2t_client *c, uint32_t session, bool read_only,
                                enum n2t_resize_policy policy);
/* Compatibility only. Valid calls return -ENOTSUP. The server derives
 * cursor presence from events sent with n2t_client_send_pointer(). */
int n2t_client_send_cursor_presence(n2t_client *c, uint32_t surface,
                                    const n2t_cursor_presence *presence);
int n2t_client_event_subscribe(n2t_client *c, uint32_t session, const char *topic);
int n2t_client_event_unsubscribe(n2t_client *c, uint32_t session, const char *topic);
int n2t_client_event_publish(n2t_client *c, uint32_t session, const char *topic, n2t_bytes payload);

#ifdef __cplusplus
}
#endif
#endif
