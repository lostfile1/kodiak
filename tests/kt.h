/* What the end-to-end tests share: a connection, requests and events. */
#pragma once
static int fails, port;
static const char *host;
#define CHECK(c, what) do { if (c) printf("ok    %s\n", what); else { printf("FAIL  %s\n", what); fails++; } fflush(stdout); } while (0)

/* One connection with its own buffers and a few events kept for later. */
typedef struct { Conn *c; Buf st; Msg m; uint32_t id, perms, txn; int nev; Msg ev[64]; } P;
static Buf b;

static void keep(P *p)
{
    if (p->nev == 64) {
        free((void *)p->ev[0].body);
        memmove(p->ev, p->ev + 1, sizeof(Msg) * 63);
        p->nev--;
    }
    Msg e = p->m;
    uint8_t *d = malloc(e.len + 1);
    memcpy(d, e.body, e.len);
    e.body = d;
    p->ev[p->nev++] = e;
}

/* "s"tring, "4" u32, "8" u64, "b"ytes (pointer, length): field id then value, for each letter. */
static void build(uint16_t type, uint32_t txn, const char *fmt, va_list ap)
{
    msg_begin(&b, type, txn);
    for (; *fmt; fmt++) {
        uint16_t f = (uint16_t)va_arg(ap, int);
        if (*fmt == 's') msg_str(&b, f, va_arg(ap, const char *));
        else if (*fmt == '4') msg_u32(&b, f, va_arg(ap, uint32_t));
        else if (*fmt == '8') msg_u64(&b, f, va_arg(ap, uint64_t));
        else { const void *d = va_arg(ap, const void *); msg_put(&b, f, d, (size_t)va_arg(ap, int)); }
    }
    msg_end(&b);
}

static int rq(P *p, uint16_t type, const char *fmt, ...)     /* 1 when the server said yes */
{
    va_list ap;
    va_start(ap, fmt);
    build(type, ++p->txn, fmt, ap);
    va_end(ap);
    if (conn_send(p->c, &b)) return 0;
    while (!conn_read_frame(p->c, &p->st, &p->m)) {
        if (p->m.txn == p->txn) return p->m.type == (type | T_OK);
        if (!p->m.txn) keep(p);
    }
    return 0;
}

static int ev(P *p, uint16_t type)                             /* the oldest event of a kind, waiting for it if need be */
{
    static uint8_t *last;
    for (int i = 0; i < p->nev; i++)
        if (p->ev[i].type == type) {
            p->m = p->ev[i];
            free(last);
            last = (uint8_t *)p->m.body;
            memmove(p->ev + i, p->ev + i + 1, sizeof(Msg) * (size_t)(p->nev - i - 1));
            p->nev--;
            return 1;
        }
    for (int i = 0; i < 40; i++) {
        struct pollfd pf = { conn_fd(p->c), POLLIN, 0 };
        (void)pf;
        if (conn_read_frame(p->c, &p->st, &p->m)) return 0;
        if (p->m.type == type) return 1;
        keep(p);
    }
    return 0;
}

static int flush(P *p) { int r = rq(p, T_PING, ""); for (int i = 0; i < p->nev; i++) free((void *)p->ev[i].body); p->nev = 0; return r; }
static int had(P *p, uint16_t type) { for (int i = 0; i < p->nev; i++) if (p->ev[i].type == type) return 1; return 0; }    /* came before now */
static int is(P *p, uint16_t f, const char *want) { char *t = msg_dup_str(&p->m, f); int r = !strcmp(t, want); free(t); return r; }
static uint32_t u(P *p, uint16_t f) { uint32_t v = 0; msg_get_u32(&p->m, f, &v); return v; }
static uint64_t uu(P *p, uint16_t f) { uint64_t v = 0; msg_get_u64(&p->m, f, &v); return v; }
