/* macOS TLS 1.3 fallback transport for the SDL2 port. See port_sdl2_apple.h
 * for why this exists (BearSSL <= TLS 1.2 vs TLS 1.3-only origins) and for
 * the ownership contract of the returned buffers.
 *
 * NSURLSession does the TLS 1.3 handshake, ALPN, chunked/h2 framing and
 * header parsing; we only mirror its result into the plain-C HAL shape.
 * Cookie storage / URL cache are disabled so the engine's own jar stays
 * the single source of truth, and redirects are refused because the core
 * follows them itself (same policy as the BearSSL path). */

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>

#include "port_sdl2_apple.h"

/* Completion-side state shared with the waiting worker thread. `abandoned`
 * is set when the wait times out: the completion handler then drops its
 * result instead of writing into the caller's dead stack frame. */
@interface EWebAppleReqState : NSObject
@property(nonatomic) dispatch_semaphore_t sem;
@property(nonatomic) BOOL done;
@property(nonatomic) BOOL abandoned;
@property(nonatomic, strong) NSData* data;
@property(nonatomic, strong) NSHTTPURLResponse* http;
@property(nonatomic, strong) NSError* error;
@end

@implementation EWebAppleReqState
@end

@interface EWebAppleTLSDelegate : NSObject <NSURLSessionDelegate, NSURLSessionTaskDelegate>
@property(nonatomic) BOOL insecure;
@end

@implementation EWebAppleTLSDelegate

- (void)URLSession:(NSURLSession*)session
    didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge
     completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition,
                                 NSURLCredential* _Nullable))completionHandler {
    (void)session;
    if([challenge.protectionSpace.authenticationMethod
            isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        if(self.insecure && trust != NULL) {
            /* Per-host certificate exception ("continue anyway"): accept the
             * chain unconditionally, exactly like the BearSSL insecure
             * wrapper does for TLS 1.2 origins. */
            completionHandler(NSURLSessionAuthChallengeUseCredential,
                              [NSURLCredential credentialForTrust:trust]);
            return;
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

- (void)URLSession:(NSURLSession*)session
                   task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                   newRequest:(NSURLRequest*)request
            completionHandler:(void (^)(NSURLRequest* _Nullable))completionHandler {
    (void)session; (void)task; (void)response; (void)request;
    completionHandler(nil);   /* the core follows redirects itself */
}

@end

/* strdup() into the strings vector; returns the index or -1 when full. */
static int apple_own_string(eweb_apple_http_t* out, const char* s) {
    if(out->string_count >= 2 * out->header_count + 2) return -1;
    char* dup = strdup(s != NULL ? s : "");
    if(dup == NULL) return -1;
    out->strings[out->string_count++] = dup;
    return out->string_count - 1;
}

bool eweb_apple_net_request(const char* url, const char* method,
                            const char* req_body, int req_body_size,
                            const eweb_http_header_t* req_headers,
                            int req_header_count, int insecure,
                            eweb_apple_http_t* out) {
    if(url == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    out->status = -1;

    @autoreleasepool {
        NSURL* nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if(nsurl == NULL) return false;

        NSURLSessionConfiguration* cfg =
            [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.HTTPCookieStorage = nil;      /* engine owns the cookie jar */
        cfg.HTTPShouldSetCookies = NO;
        cfg.URLCache = nil;
        cfg.timeoutIntervalForRequest = 40;
        cfg.timeoutIntervalForResource = 60;

        EWebAppleTLSDelegate* delegate = [[EWebAppleTLSDelegate alloc] init];
        delegate.insecure = insecure ? YES : NO;
        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 1;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg
                                                              delegate:delegate
                                                         delegateQueue:queue];

        NSMutableURLRequest* req =
            [NSMutableURLRequest requestWithURL:nsurl
                                    cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                timeoutInterval:40];
        req.HTTPMethod = [NSString stringWithUTF8String:
                          (method != NULL && method[0]) ? method : "GET"];
        [req setValue:@EWEB_PORT_HTTP_UA forHTTPHeaderField:@"User-Agent"];
        [req setValue:@EWEB_PORT_HTTP_CH_UA forHTTPHeaderField:@"Sec-CH-UA"];
        [req setValue:@"?0" forHTTPHeaderField:@"Sec-CH-UA-Mobile"];
        [req setValue:@"\"" EWEB_PORT_HTTP_UA_PLATFORM "\""
            forHTTPHeaderField:@"Sec-CH-UA-Platform"];
        for(int i = 0; i < req_header_count; i++) {
            if(req_headers[i].key == NULL) continue;
            [req setValue:[NSString stringWithUTF8String:
                           req_headers[i].value ? req_headers[i].value : ""]
                forHTTPHeaderField:[NSString stringWithUTF8String:req_headers[i].key]];
        }
        if(req_body != NULL && req_body_size > 0)
            req.HTTPBody = [NSData dataWithBytes:req_body length:(NSUInteger)req_body_size];

        EWebAppleReqState* state = [[EWebAppleReqState alloc] init];
        state.sem = dispatch_semaphore_create(0);
        NSURLSessionDataTask* task =
            [session dataTaskWithRequest:req
                       completionHandler:^(NSData* data, NSURLResponse* response,
                                           NSError* error) {
                @synchronized(state) {
                    if(!state.abandoned) {
                        state.data = data;
                        state.http = [response isKindOfClass:[NSHTTPURLResponse class]]
                                         ? (NSHTTPURLResponse*)response : nil;
                        state.error = error;
                        state.done = YES;
                        dispatch_semaphore_signal(state.sem);
                    }
                }
                [session finishTasksAndInvalidate];
            }];
        [task resume];

        if(dispatch_semaphore_wait(state.sem,
                                   dispatch_time(DISPATCH_TIME_NOW,
                                                 (int64_t)45 * NSEC_PER_SEC)) != 0) {
            [task cancel];
            /* Give the cancellation completion a moment, then detach: the
             * handler must not write into this frame after we return. */
            dispatch_semaphore_wait(state.sem,
                                    dispatch_time(DISPATCH_TIME_NOW,
                                                  (int64_t)5 * NSEC_PER_SEC));
            @synchronized(state) {
                if(!state.done) {
                    state.abandoned = YES;
                    return false;
                }
            }
        }

        NSData* data = nil;
        NSHTTPURLResponse* http = nil;
        NSError* error = nil;
        @synchronized(state) {
            data = state.data;
            http = state.http;
            error = state.error;
        }

        if(error != nil || http == nil) {
            out->error = 1;
            const char* msg = error != NULL
                                  ? error.localizedDescription.UTF8String
                                  : "no HTTP response";
            out->error_msg = strdup(msg != NULL ? msg : "unknown error");
            return true;
        }

        out->status = (int)http.statusCode;
        NSDictionary* fields = http.allHeaderFields;
        NSUInteger n = fields.count;
        if(n > 0) {
            out->headers = (eweb_http_header_t*)calloc(n, sizeof(eweb_http_header_t));
            out->strings = (char**)malloc((2 * n + 2) * sizeof(char*));
            if(out->headers == NULL || out->strings == NULL) {
                free(out->headers);
                free(out->strings);
                memset(out, 0, sizeof(*out));
                out->status = -1;
                return false;
            }
            out->header_count = (int)n;
            __block int idx = 0;
            [fields enumerateKeysAndObjectsUsingBlock:^(id key, id value, BOOL* stop) {
                (void)stop;
                int ki = apple_own_string(out, [key description].UTF8String);
                int vi = apple_own_string(out, [value description].UTF8String);
                if(ki >= 0 && vi >= 0 && idx < out->header_count) {
                    out->headers[idx].key = out->strings[ki];
                    out->headers[idx].value = out->strings[vi];
                    idx++;
                }
            }];
            out->header_count = idx;
        }
        if(data != NULL && data.length > 0) {
            out->body = (uint8_t*)malloc(data.length);
            if(out->body != NULL) {
                memcpy(out->body, data.bytes, data.length);
                out->body_size = (int)data.length;
            }
        }
        return true;
    }
}