#ifndef EWEB_PORT_SDL2_APPLE_H
#define EWEB_PORT_SDL2_APPLE_H

/* macOS-only TLS fallback for the SDL2 port (port_sdl2_apple.m).
 *
 * libtinyhttpsc (BearSSL) tops out at TLS 1.2. Origins that only speak
 * TLS 1.3 (wolfSSL/mbedTLS configs with the 1.2 floor raised) answer its
 * ClientHello with fatal alert protocol_version, so the request can never
 * succeed there no matter what the certificate trust settings are. On
 * Darwin the port retries such handshakes through NSURLSession, which
 * negotiates TLS 1.3 and parses the response (status/headers/chunked/h2)
 * for us. The per-host certificate exception table stays authoritative:
 * `insecure` accepts any server trust, otherwise system validation runs.
 *
 * Every pointer handed back in eweb_apple_http_t is malloc()d; ownership
 * transfers to the caller (the port files them into sdl_http_t and frees
 * them in net.free_response). */

#include "ewebview_port.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int                  status;        /* HTTP status, -1 on transport error */
    int                  error;         /* 1 = transport/TLS failure */
    char*                error_msg;     /* malloc()d reason, NULL when none */
    uint8_t*             body;          /* malloc()d body, NULL when none */
    int                  body_size;
    eweb_http_header_t*  headers;       /* calloc()d (key,value) index */
    int                  header_count;
    char**               strings;       /* malloc()d vector owning the strdup'd
                                         * header key/value strings above */
    int                  string_count;
} eweb_apple_http_t;

/* Runs the request synchronously (semaphore wait, 40 s request timeout).
 * Returns true when a result was produced (including transport errors,
 * reported through out->error); false only on internal failure, in which
 * case out is left zeroed and the caller keeps the BearSSL error. */
bool eweb_apple_net_request(const char* url, const char* method,
                            const char* req_body, int req_body_size,
                            const eweb_http_header_t* req_headers,
                            int req_header_count, int insecure,
                            eweb_apple_http_t* out);

#ifdef __cplusplus
}
#endif

#endif /* EWEB_PORT_SDL2_APPLE_H */