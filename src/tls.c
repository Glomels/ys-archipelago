/*
 * tls.c — minimal TLS client over a connected socket using Windows Schannel.
 * See tls.h for the interface.
 *
 * Schannel never touches the socket itself: we feed it bytes we received
 * and it hands back bytes to send. The handshake is a loop of
 * InitializeSecurityContext calls; after that, EncryptMessage wraps outgoing
 * data and DecryptMessage unwraps incoming records.
 */
#define SECURITY_WIN32
#include <winsock2.h>
#include <windows.h>
#include <sspi.h>
#include <schannel.h>
#include <stdio.h>
#include <string.h>
#include "tls.h"

#define TLS_IN_SIZE  (64 * 1024)   /* encrypted bytes received but not yet decrypted */
#define TLS_REC_SIZE (32 * 1024)   /* one TLS record (max ~16 KB + overhead) */

static const DWORD ISC_FLAGS =
    ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
    ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_USE_SUPPLIED_CREDS;

static SOCKET     t_sock = INVALID_SOCKET;
static CredHandle t_cred;  static BOOL t_have_cred = FALSE;
static CtxtHandle t_ctx;   static BOOL t_have_ctx  = FALSE;
static SecPkgContext_StreamSizes t_sizes;
static char t_host[256];

static char t_in[TLS_IN_SIZE];
static int  t_in_len = 0;

static char t_plain[TLS_REC_SIZE];          /* decrypted, not yet returned */
static int  t_plain_len = 0, t_plain_pos = 0;

static char t_rec[TLS_REC_SIZE];            /* scratch for outgoing records */

static SECURITY_STATUS t_status = SEC_E_OK;

static void set_buf(SecBuffer *b, unsigned long type, void *p, unsigned long len) {
    b->BufferType = type;
    b->pvBuffer   = p;
    b->cbBuffer   = len;
}

static BOOL send_all(const char *p, int n) {
    while (n > 0) {
        int s = send(t_sock, p, n, 0);
        if (s <= 0) return FALSE;
        p += s;
        n -= s;
    }
    return TRUE;
}

/* Send a token Schannel produced (if any) and free it. */
static BOOL send_token(SecBuffer *out) {
    BOOL ok = TRUE;
    if (out->pvBuffer) {
        if (out->cbBuffer > 0) ok = send_all((const char *)out->pvBuffer, (int)out->cbBuffer);
        FreeContextBuffer(out->pvBuffer);
        out->pvBuffer = NULL;
    }
    return ok;
}

/* Drive the handshake until it completes.
 * initial = TRUE starts a new context. FALSE continues the existing one
 * (renegotiation, or TLS 1.3 post-handshake messages, which Schannel reports
 * as SEC_I_RENEGOTIATE) using whatever bytes are already in t_in. */
static BOOL tls_handshake(BOOL initial) {
    SecBuffer outb[1];
    SecBufferDesc outd = { SECBUFFER_VERSION, 1, outb };
    DWORD attrs;

    if (initial) {
        set_buf(&outb[0], SECBUFFER_TOKEN, NULL, 0);
        t_status = InitializeSecurityContextA(&t_cred, NULL, t_host, ISC_FLAGS, 0, 0,
                                              NULL, 0, &t_ctx, &outd, &attrs, NULL);
        if (t_status != SEC_I_CONTINUE_NEEDED) return FALSE;
        t_have_ctx = TRUE;
        if (!send_token(&outb[0])) return FALSE;           /* ClientHello */
    }

    BOOL need_more = (t_in_len == 0);
    int timeouts = 0;
    for (;;) {
        if (need_more) {
            if (t_in_len >= TLS_IN_SIZE) return FALSE;
            int n = recv(t_sock, t_in + t_in_len, TLS_IN_SIZE - t_in_len, 0);
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAETIMEDOUT && ++timeouts < 100)
                continue;                                    /* socket has a short timeout */
            if (n <= 0) return FALSE;
            t_in_len += n;
        }

        SecBuffer inb[2];
        set_buf(&inb[0], SECBUFFER_TOKEN, t_in, (unsigned long)t_in_len);
        set_buf(&inb[1], SECBUFFER_EMPTY, NULL, 0);
        SecBufferDesc ind = { SECBUFFER_VERSION, 2, inb };
        set_buf(&outb[0], SECBUFFER_TOKEN, NULL, 0);

        t_status = InitializeSecurityContextA(&t_cred, &t_ctx, t_host, ISC_FLAGS, 0, 0,
                                              &ind, 0, NULL, &outd, &attrs, NULL);

        if (t_status == SEC_E_INCOMPLETE_MESSAGE) {          /* need more bytes */
            need_more = TRUE;
            continue;
        }

        /* Send whatever Schannel produced, including a TLS alert on failure. */
        if (!send_token(&outb[0])) return FALSE;

        if (t_status != SEC_E_OK && t_status != SEC_I_CONTINUE_NEEDED) return FALSE;

        /* Bytes Schannel didn't consume belong to the next message. */
        if (inb[1].BufferType == SECBUFFER_EXTRA && inb[1].cbBuffer > 0) {
            memmove(t_in, t_in + (t_in_len - (int)inb[1].cbBuffer), inb[1].cbBuffer);
            t_in_len = (int)inb[1].cbBuffer;
            need_more = FALSE;
        } else {
            t_in_len = 0;
            need_more = TRUE;
        }

        if (t_status == SEC_E_OK) return TRUE;
    }
}

BOOL tls_connect(SOCKET s, const char *host) {
    tls_close();
    t_sock = s;
    snprintf(t_host, sizeof(t_host), "%s", host);

    SCHANNEL_CRED sc;
    memset(&sc, 0, sizeof(sc));
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    /* Validate the server certificate against Windows' trusted roots and the
     * host name; don't offer a client certificate. Protocols: system default. */
    sc.dwFlags = SCH_CRED_AUTO_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;

    t_status = AcquireCredentialsHandleA(NULL, (LPSTR)UNISP_NAME_A, SECPKG_CRED_OUTBOUND,
                                         NULL, &sc, NULL, NULL, &t_cred, NULL);
    if (t_status != SEC_E_OK) return FALSE;
    t_have_cred = TRUE;

    if (!tls_handshake(TRUE)) { SECURITY_STATUS st = t_status; tls_close(); t_status = st; return FALSE; }

    t_status = QueryContextAttributesA(&t_ctx, SECPKG_ATTR_STREAM_SIZES, &t_sizes);
    if (t_status != SEC_E_OK) { SECURITY_STATUS st = t_status; tls_close(); t_status = st; return FALSE; }
    return TRUE;
}

int tls_send(const char *buf, int len) {
    int sent = 0;
    while (sent < len) {
        int chunk = len - sent;
        if (chunk > (int)t_sizes.cbMaximumMessage) chunk = (int)t_sizes.cbMaximumMessage;
        if ((int)(t_sizes.cbHeader + chunk + t_sizes.cbTrailer) > TLS_REC_SIZE)
            chunk = TLS_REC_SIZE - (int)(t_sizes.cbHeader + t_sizes.cbTrailer);

        char *hdr  = t_rec;
        char *data = t_rec + t_sizes.cbHeader;
        char *trl  = data + chunk;
        memcpy(data, buf + sent, chunk);

        SecBuffer b[4];
        set_buf(&b[0], SECBUFFER_STREAM_HEADER,  hdr,  t_sizes.cbHeader);
        set_buf(&b[1], SECBUFFER_DATA,           data, (unsigned long)chunk);
        set_buf(&b[2], SECBUFFER_STREAM_TRAILER, trl,  t_sizes.cbTrailer);
        set_buf(&b[3], SECBUFFER_EMPTY,          NULL, 0);
        SecBufferDesc d = { SECBUFFER_VERSION, 4, b };

        t_status = EncryptMessage(&t_ctx, 0, &d, 0);
        if (t_status != SEC_E_OK) { WSASetLastError(WSAECONNABORTED); return SOCKET_ERROR; }

        int total = (int)(b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer);
        if (!send_all(t_rec, total)) return SOCKET_ERROR;
        sent += chunk;
    }
    return len;
}

int tls_recv(char *buf, int len) {
    for (;;) {
        /* 1. Hand out decrypted bytes left over from a previous record. */
        if (t_plain_pos < t_plain_len) {
            int n = t_plain_len - t_plain_pos;
            if (n > len) n = len;
            memcpy(buf, t_plain + t_plain_pos, n);
            t_plain_pos += n;
            return n;
        }

        /* 2. Try to decrypt a record from what we've received. */
        if (t_in_len > 0) {
            SecBuffer b[4];
            set_buf(&b[0], SECBUFFER_DATA, t_in, (unsigned long)t_in_len);
            set_buf(&b[1], SECBUFFER_EMPTY, NULL, 0);
            set_buf(&b[2], SECBUFFER_EMPTY, NULL, 0);
            set_buf(&b[3], SECBUFFER_EMPTY, NULL, 0);
            SecBufferDesc d = { SECBUFFER_VERSION, 4, b };

            t_status = DecryptMessage(&t_ctx, &d, 0, NULL);

            if (t_status == SEC_E_OK || t_status == SEC_I_RENEGOTIATE ||
                t_status == SEC_I_CONTEXT_EXPIRED) {
                SecBuffer *data = NULL, *extra = NULL;
                for (int i = 0; i < 4; i++) {
                    if (b[i].BufferType == SECBUFFER_DATA && !data) data = &b[i];
                    if (b[i].BufferType == SECBUFFER_EXTRA && !extra) extra = &b[i];
                }
                /* Decryption happens in place inside t_in: copy the plaintext
                 * out before moving the leftover bytes over it. */
                t_plain_len = t_plain_pos = 0;
                if (data && data->cbBuffer > 0) {
                    int n = (int)data->cbBuffer;
                    if (n > TLS_REC_SIZE) n = TLS_REC_SIZE;
                    memcpy(t_plain, data->pvBuffer, n);
                    t_plain_len = n;
                }
                if (extra && extra->cbBuffer > 0) {
                    memmove(t_in, t_in + (t_in_len - (int)extra->cbBuffer), extra->cbBuffer);
                    t_in_len = (int)extra->cbBuffer;
                } else {
                    t_in_len = 0;
                }

                if (t_status == SEC_I_CONTEXT_EXPIRED) return 0;   /* server sent close_notify */
                if (t_status == SEC_I_RENEGOTIATE && !tls_handshake(FALSE)) {
                    WSASetLastError(WSAECONNABORTED);
                    return SOCKET_ERROR;
                }
                continue;      /* return the plaintext (if any) or decrypt the next record */
            }
            if (t_status != SEC_E_INCOMPLETE_MESSAGE) {
                WSASetLastError(WSAECONNABORTED);
                return SOCKET_ERROR;
            }
            /* incomplete record: fall through and read more */
        }

        /* 3. Read more encrypted bytes from the socket. */
        if (t_in_len >= TLS_IN_SIZE) { WSASetLastError(WSAECONNABORTED); return SOCKET_ERROR; }
        int n = recv(t_sock, t_in + t_in_len, TLS_IN_SIZE - t_in_len, 0);
        if (n <= 0) return n;   /* 0 = closed; -1 = error or timeout (see WSAGetLastError) */
        t_in_len += n;
    }
}

void tls_close(void) {
    if (t_have_ctx)  { DeleteSecurityContext(&t_ctx);   t_have_ctx  = FALSE; }
    if (t_have_cred) { FreeCredentialsHandle(&t_cred);  t_have_cred = FALSE; }
    t_in_len = 0;
    t_plain_len = t_plain_pos = 0;
    t_sock = INVALID_SOCKET;
}

long tls_last_status(void) {
    return (long)t_status;
}
