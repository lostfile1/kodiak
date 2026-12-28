/* Kodiak client: this person's own keys, encrypted private messages, and
 * logging in with a key. The server never sees any of the private parts. */
#ifndef CRYPT_H
#define CRYPT_H
#include "knet.h"

#define SEAL_MAX 16384                       /* longest text that can be sealed */

/* Load the identity file (made on first use). 0 on success. */
int crypt_init(char *err, size_t errlen);
const char *crypt_path(void);                /* where it is kept */

/* The key others use to write to us on one server. It is a different one
 * on every server, so two servers cannot tell that we are the same person. */
void crypt_use_server(const uint8_t server_fp[32]);
const uint8_t *crypt_pubkey(void);           /* 32 bytes; NULL before crypt_use_server() */

/* Logging in with a key instead of a password. */
const uint8_t *crypt_signkey(void);          /* 32 bytes */
int crypt_login(Conn *c, Buf *b, const char *login);    /* adds SIGN_KEY and SIGNATURE */

/* Returns the sealed length, 0 on failure; out needs len + 160 bytes. */
size_t crypt_seal(const uint8_t peer[32], const char *text, size_t len, uint8_t *out);
/* malloc'd text and when it was written, or NULL if it is not genuine, was
 * not meant for us, or has been received before. */
char *crypt_open(const uint8_t peer[32], const uint8_t *in, size_t len, uint64_t *when);

/* Which key someone had last time on this server. 0 never seen, 1 the same,
 * 2 a different one. crypt_peer_trust() accepts the one they have now. */
int crypt_peer_check(const char *server, const char *who, const uint8_t key[32]);
void crypt_peer_trust(const char *server, const char *who, const uint8_t key[32]);
/* Twelve groups of digits that are the same on both ends when nobody is in between. */
void crypt_safety(const uint8_t peer[32], char out[80]);
#endif
