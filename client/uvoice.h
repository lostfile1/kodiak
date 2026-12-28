/* Kodiak client: voice over UDP, with the key the server gave us over TLS.
 * If the server's answers do not come through (a firewall, say),
 * uvoice_live() stays 0 and voice goes over the normal connection. */
#ifndef UVOICE_H
#define UVOICE_H
#include "knet.h"

int uvoice_open(Conn *c, int port, const uint8_t id[8], const uint8_t key[32]);   /* a descriptor to watch, or -1 */
void uvoice_close(void);
int uvoice_fd(void);
void uvoice_tick(void);                      /* call about every second */
int uvoice_live(void);                       /* the server has answered in the last few seconds */
int uvoice_send(int private_, uint32_t target, const uint8_t *audio, int len);    /* 0 when sent */
/* Hand over what has arrived. room is 0 for a call from one person. */
void uvoice_read(void (*heard)(uint32_t room, uint32_t user, const uint8_t *audio, int len, int seq));
#endif
