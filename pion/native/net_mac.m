#import <Foundation/Foundation.h>
#include <stdatomic.h>
#include "moonbit.h"

extern void rc_post_json(NSDictionary *event);

static NSString *mb_to_ns(moonbit_bytes_t b) {
  int len = Moonbit_array_length(b);
  if (len <= 0) return @"";
  return [[NSString alloc] initWithBytes:b length:(NSUInteger)len encoding:NSUTF8StringEncoding] ?: @"";
}

static moonbit_bytes_t ns_to_mb(NSString *s) {
  NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
  moonbit_bytes_t out = moonbit_make_bytes((int)d.length, 0);
  if (d.length > 0) memcpy(out, d.bytes, d.length);
  return out;
}

@interface RCSSEDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, assign) int32_t reqId;
@property(nonatomic, strong) NSMutableData *buf;
@property(nonatomic, copy) NSString *eventName;
@property(nonatomic, strong) NSMutableString *eventData;
@property(nonatomic, assign) NSInteger statusCode;
@end

@implementation RCSSEDelegate
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
    didReceiveResponse:(NSURLResponse *)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
  (void)session; (void)task;
  if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
    self.statusCode = ((NSHTTPURLResponse *)response).statusCode;
  }
  completionHandler(NSURLSessionResponseAllow);
}

- (void)flushLine:(NSString *)line {
  if (line.length == 0) {
    if (self.eventData.length > 0) {
      NSString *data = [self.eventData copy];
      if ([data hasSuffix:@"\n"]) data = [data substringToIndex:data.length - 1];
      rc_post_json(@{
        @"do": @"sse",
        @"id": @(self.reqId),
        @"event": self.eventName ?: @"message",
        @"data": data
      });
      [self.eventData setString:@""];
      self.eventName = @"message";
    }
    return;
  }
  if ([line hasPrefix:@":"]) return;
  NSRange colon = [line rangeOfString:@":"];
  NSString *field = colon.location == NSNotFound ? line : [line substringToIndex:colon.location];
  NSString *val = colon.location == NSNotFound ? @"" : [line substringFromIndex:colon.location + 1];
  if ([val hasPrefix:@" "]) val = [val substringFromIndex:1];
  if ([field isEqualToString:@"event"]) {
    self.eventName = val;
  } else if ([field isEqualToString:@"data"]) {
    [self.eventData appendString:val];
    [self.eventData appendString:@"\n"];
  }
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
  (void)session; (void)task;
  [self.buf appendData:data];
  const uint8_t *bytes = (const uint8_t *)self.buf.bytes;
  NSUInteger len = self.buf.length;
  NSUInteger start = 0;
  for (NSUInteger i = 0; i < len; i++) {
    if (bytes[i] == '\n') {
      NSUInteger lineLen = i - start;
      if (lineLen > 0 && bytes[start + lineLen - 1] == '\r') lineLen--;
      NSString *line = [[NSString alloc] initWithBytes:bytes + start length:lineLen encoding:NSUTF8StringEncoding] ?: @"";
      [self flushLine:line];
      start = i + 1;
    }
  }
  if (start > 0) {
    [self.buf replaceBytesInRange:NSMakeRange(0, start) withBytes:NULL length:0];
  }
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
  (void)session; (void)task;
  [self flushLine:@""];
  rc_post_json(@{
    @"do": @"sse_end",
    @"id": @(self.reqId),
    @"status": @(self.statusCode),
    @"error": error ? (error.localizedDescription ?: @"Stream failed") : @""
  });
}
@end

static NSURLSession *shared_http_session(void) {
  static NSURLSession *sess = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.timeoutIntervalForRequest = 60.0;
    cfg.timeoutIntervalForResource = 180.0;
    sess = [NSURLSession sessionWithConfiguration:cfg];
  });
  return sess;
}

void rc_http_req(
  int32_t req_id,
  moonbit_bytes_t method,
  moonbit_bytes_t url,
  moonbit_bytes_t token,
  moonbit_bytes_t body,
  moonbit_bytes_t accept,
  moonbit_bytes_t save_path
) {
  NSString *mStr = mb_to_ns(method);
  NSString *uStr = mb_to_ns(url);
  NSString *tStr = mb_to_ns(token);
  NSString *bStr = mb_to_ns(body);
  NSString *aStr = mb_to_ns(accept);
  NSString *sStr = mb_to_ns(save_path);

  NSURL *nsUrl = [NSURL URLWithString:uStr];
  if (!nsUrl) {
    rc_post_json(@{@"do": @"http", @"id": @(req_id), @"status": @(0), @"body": @"", @"auth_token": @"", @"error": @"Invalid URL"});
    return;
  }

  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
  req.HTTPMethod = mStr.length > 0 ? mStr : @"GET";
  [req setValue:aStr.length > 0 ? aStr : @"application/json" forHTTPHeaderField:@"Accept"];
  if (tStr.length > 0) {
    [req setValue:[NSString stringWithFormat:@"Bearer %@", tStr] forHTTPHeaderField:@"Authorization"];
  }
  if (bStr.length > 0) {
    req.HTTPBody = [bStr dataUsingEncoding:NSUTF8StringEncoding];
    [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
  }

  if ([aStr isEqualToString:@"text/event-stream"]) {
    RCSSEDelegate *del = [RCSSEDelegate new];
    del.reqId = req_id;
    del.buf = [NSMutableData new];
    del.eventName = @"message";
    del.eventData = [NSMutableString new];
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.HTTPShouldSetCookies = NO;
    cfg.timeoutIntervalForRequest = 60.0;
    NSURLSession *sseSess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
    NSURLSessionDataTask *task = [sseSess dataTaskWithRequest:req];
    [task resume];
    [sseSess finishTasksAndInvalidate];
    return;
  }

  NSURLSessionDataTask *task = [shared_http_session() dataTaskWithRequest:req
      completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        NSInteger status = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
        NSString *renewed = @"";
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
          NSString *h = [((NSHTTPURLResponse *)resp) valueForHTTPHeaderField:@"set-auth-token"];
          if (h) renewed = h;
        }
        if (err) {
          rc_post_json(@{
            @"do": @"http",
            @"id": @(req_id),
            @"status": @(status),
            @"body": @"",
            @"auth_token": renewed,
            @"error": err.localizedDescription ?: @"Network error"
          });
          return;
        }
        if (sStr.length > 0 && status >= 200 && status < 300) {
          NSString *dir = sStr.stringByDeletingLastPathComponent;
          if (dir.length > 0) {
            [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
          }
          BOOL ok = [data writeToFile:sStr atomically:YES];
          rc_post_json(@{
            @"do": @"http",
            @"id": @(req_id),
            @"status": @(status),
            @"body": ok ? sStr : @"",
            @"auth_token": renewed,
            @"error": ok ? @"" : @"Failed to save downloaded file"
          });
          return;
        }
        NSString *bodyText = data.length > 0
            ? ([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"")
            : @"";
        rc_post_json(@{
          @"do": @"http",
          @"id": @(req_id),
          @"status": @(status),
          @"body": bodyText,
          @"auth_token": renewed,
          @"error": @""
        });
      }];
  [task resume];
}

void rc_http_put_slice(
  int32_t req_id,
  moonbit_bytes_t url,
  moonbit_bytes_t token,
  moonbit_bytes_t file_path,
  int64_t offset,
  int64_t length
) {
  NSString *uStr = mb_to_ns(url);
  NSString *tStr = mb_to_ns(token);
  NSString *fStr = mb_to_ns(file_path);

  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSFileHandle *fh = [NSFileHandle fileHandleForReadingAtPath:fStr];
    if (!fh) {
      rc_post_json(@{@"do": @"http", @"id": @(req_id), @"status": @(0), @"body": @"", @"auth_token": @"", @"error": @"Cannot open audio file"});
      return;
    }
    [fh seekToFileOffset:(unsigned long long)(offset > 0 ? offset : 0)];
    NSData *chunk = [fh readDataOfLength:(NSUInteger)(length > 0 ? length : 0)];
    [fh closeFile];

    NSURL *nsUrl = [NSURL URLWithString:uStr];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
    req.HTTPMethod = @"PUT";
    [req setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];
    [req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
    if (tStr.length > 0) {
      [req setValue:[NSString stringWithFormat:@"Bearer %@", tStr] forHTTPHeaderField:@"Authorization"];
    }
    NSURLSessionUploadTask *task = [shared_http_session() uploadTaskWithRequest:req fromData:chunk
        completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
          NSInteger status = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
          NSString *bodyText = data.length > 0
              ? ([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"")
              : @"";
          rc_post_json(@{
            @"do": @"http",
            @"id": @(req_id),
            @"status": @(status),
            @"body": bodyText,
            @"auth_token": @"",
            @"error": err ? (err.localizedDescription ?: @"Upload part failed") : @""
          });
        }];
    [task resume];
  });
}

static NSURLSessionWebSocketTask *wsTask = nil;
static _Atomic int wsOpen = 0;

static void ws_pump_receive(NSURLSessionWebSocketTask *task) {
  [task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage *msg, NSError *err) {
    if (err || !msg) {
      if (wsTask == task) {
        atomic_store(&wsOpen, 0);
        rc_post_json(@{@"do": @"ws_status", @"state": @"closed", @"error": err ? (err.localizedDescription ?: @"") : @""});
      }
      return;
    }
    if (msg.type == NSURLSessionWebSocketMessageTypeString && msg.string) {
      rc_post_json(@{@"do": @"ws_msg", @"text": msg.string});
    }
    if (wsTask == task && atomic_load(&wsOpen)) {
      ws_pump_receive(task);
    }
  }];
}

void rc_ws_close(void);

int32_t rc_ws_connect(moonbit_bytes_t url, moonbit_bytes_t auth_header, moonbit_bytes_t origin) {
  rc_ws_close();
  NSString *uStr = mb_to_ns(url);
  NSString *aStr = mb_to_ns(auth_header);
  NSString *oStr = mb_to_ns(origin);
  NSURL *nsUrl = [NSURL URLWithString:uStr];
  if (!nsUrl) return 0;

  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
  if (aStr.length > 0) [req setValue:aStr forHTTPHeaderField:@"Authorization"];
  if (oStr.length > 0) [req setValue:oStr forHTTPHeaderField:@"Origin"];

  NSURLSessionWebSocketTask *task = [shared_http_session() webSocketTaskWithRequest:req];
  wsTask = task;
  atomic_store(&wsOpen, 1);
  [task resume];
  rc_post_json(@{@"do": @"ws_status", @"state": @"live", @"error": @""});
  ws_pump_receive(task);
  return 1;
}

int32_t rc_ws_send_cstr(const char *utf8) {
  if (!utf8 || !wsTask || !atomic_load(&wsOpen)) return 0;
  NSString *s = [NSString stringWithUTF8String:utf8];
  if (!s) return 0;
  NSURLSessionWebSocketMessage *msg = [[NSURLSessionWebSocketMessage alloc] initWithString:s];
  [wsTask sendMessage:msg completionHandler:^(NSError *err) { (void)err; }];
  return 1;
}

int32_t rc_ws_send(moonbit_bytes_t text) {
  if (!wsTask || !atomic_load(&wsOpen)) return 0;
  NSString *s = mb_to_ns(text);
  NSURLSessionWebSocketMessage *msg = [[NSURLSessionWebSocketMessage alloc] initWithString:s];
  [wsTask sendMessage:msg completionHandler:^(NSError *err) { (void)err; }];
  return 1;
}

void rc_ws_close(void) {
  atomic_store(&wsOpen, 0);
  if (wsTask) {
    [wsTask cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
    wsTask = nil;
  }
}

moonbit_bytes_t rc_http_probe(moonbit_bytes_t url) {
  NSString *uStr = mb_to_ns(url);
  NSURL *nsUrl = [NSURL URLWithString:uStr];
  if (!nsUrl) return ns_to_mb(@"{\"ok\":false,\"status\":0,\"error\":\"invalid url\"}");

  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  __block NSInteger status = 0;
  __block NSUInteger bodyLen = 0;
  __block NSString *errText = @"";
  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
  req.timeoutInterval = 12.0;
  [[shared_http_session() dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
    if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
      status = ((NSHTTPURLResponse *)resp).statusCode;
    }
    bodyLen = data.length;
    if (err) errText = err.localizedDescription ?: @"request failed";
    dispatch_semaphore_signal(sem);
  }] resume];
  dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
  NSString *res = [NSString stringWithFormat:@"{\"ok\":%s,\"status\":%ld,\"bytes\":%lu,\"error\":\"%@\"}",
      (status > 0) ? "true" : "false", (long)status, (unsigned long)bodyLen,
      [errText stringByReplacingOccurrencesOfString:@"\"" withString:@"'"]];
  return ns_to_mb(res);
}
