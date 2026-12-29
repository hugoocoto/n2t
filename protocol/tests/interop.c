#include "n2t_client.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    uint8_t bytes[128];
    n2t_header h = {4, N2T_OP_SESSION_LIST_MANAGED, 0, 0};
    assert(n2t_encode_header(bytes, 12, &h) == 12);
    assert(n2t_encode_session_list_managed(bytes + 12, 4, &(n2t_session_list_managed){42}) == 4);
    assert(!memcmp(bytes, "\x04\0\0\0\x11\x06\0\0\0\0\0\0\x2a\0\0\0", 16));
    assert(fwrite(bytes, 1, 16, stdout) == 16);
    n2t_session_history_reply history = {.request_id = 43,
                                         .revision = UINT64_C(0xfedcba9876543210)};
    assert(n2t_encode_session_history_reply(bytes, sizeof bytes, &history) == 28);
    assert(fwrite(bytes, 1, 28, stdout) == 28);
    n2t_management_reply reply;
    h.opcode = N2T_OP_SESSION_SNAPSHOT;
    h.payload_len = 9;
    n2t_session_snapshot bad = {42, {bytes + 64, 1}};
    assert(n2t_encode_session_snapshot(bytes, sizeof bytes, &bad) == 9);
    assert(n2t_client_decode_management(&reply, &h, bytes, 9) < 0);
    h.opcode = N2T_OP_MGMT_ERROR;
    n2t_mgmt_error err = {42, N2T_OP_SESSION_LAUNCH, N2T_MGMT_CODE_DENIED, {"é", 2}};
    h.payload_len = 14;
    assert(n2t_encode_mgmt_error(bytes, sizeof bytes, &err) == 14);
    assert(!n2t_client_decode_management(&reply, &h, bytes, 14));
    bytes[13] = 0;
    assert(n2t_client_decode_management(&reply, &h, bytes, 14) < 0);
}
