/* Only linked into the optional P7.2 text archive test. */
#include "n2t_client.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int pipe_fd(const char *s, char **end)
{
    errno = 0;
    long fd = strtol(s, end, 10);
    return *s >= '0' && *s <= '9' && !errno && fd <= INT_MAX ? (int)fd : -1;
}

n2t_client *__wrap_n2t_client_connect_uri(const char *uri, const n2t_client_crypto *crypto)
{
    char *end;
    int rd, wr;
    if (crypto || !uri || strncmp(uri, "pipes:", 6) ||
        (rd = pipe_fd(uri + 6, &end)) < 0 || *end != ',' ||
        (wr = pipe_fd(end + 1, &end)) < 0 || *end) {
        errno = EINVAL;
        return NULL;
    }
    n2t_transport *t = n2t_transport_stdio_open(rd, wr);
    if (!t)
        return NULL;
    n2t_client *client = n2t_client_from_transport(t);
    if (!client)
        n2t_transport_destroy(t);
    return client;
}
