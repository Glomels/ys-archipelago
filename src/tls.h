/*
 * tls.h — minimal TLS client over an already-connected socket, using
 * Windows' built-in Schannel (no external libraries). One connection at a time.
 *
 * tls_send / tls_recv behave like send / recv:
 *   tls_recv returns >0 bytes, 0 when the server closed the connection,
 *   or SOCKET_ERROR (-1) with WSAGetLastError() set. A socket receive
 *   timeout (SO_RCVTIMEO) still shows up as SOCKET_ERROR + WSAETIMEDOUT.
 */
#ifndef TLS_H
#define TLS_H

#include <winsock2.h>
#include <windows.h>

/* Run the TLS handshake on connected socket s. host is the server name:
 * it's sent as SNI and the server's certificate must match it.
 * Returns TRUE on success; on failure see tls_last_status(). */
BOOL tls_connect(SOCKET s, const char *host);

int  tls_send(const char *buf, int len);
int  tls_recv(char *buf, int len);

/* Free the TLS state. Does NOT close the socket; the caller owns it. */
void tls_close(void);

/* Last Schannel status code (SECURITY_STATUS), for logging failures. */
long tls_last_status(void);

#endif
