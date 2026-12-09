#ifndef BL_NET_INT_H
#define BL_NET_INT_H
#include <stddef.h>
#include <stdint.h>
void   bl_sha1(const void *data, size_t len, uint8_t out[20]);
size_t bl_base64_encode(const void *data, size_t len, char *out); /* out needs 4*((len+2)/3)+1 bytes; NUL terminated */
long   bl_base64_decode(const char *in, size_t len, uint8_t *out); /* decoded length or -1 */
void   bl_ws_accept_key(const char *key, char out[29]);           /* Sec-WebSocket-Accept value */
#endif
