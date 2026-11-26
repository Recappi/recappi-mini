#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <Security/Security.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "moonbit.h"

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
extern NSWindow *mb_app_window_of(int wid);
extern void mb_app_manage_window(int wid);
extern void mb_app_window_clear(int wid);
extern void mb_host_window_drag(void);
extern void mb_app_set_reopen(void (*fn)(void));
extern int mb_render_snapshot(const char *path);
extern void rc_audio_stop(void);

static NSStatusItem *statusItem;

static moonbit_bytes_t rc_data(NSData *data) {
  moonbit_bytes_t bytes = moonbit_make_bytes((int)data.length, 0);
  if (data.length) memcpy(bytes, data.bytes, data.length);
  return bytes;
}

static moonbit_bytes_t rc_string(NSString *s) {
  return rc_data([s dataUsingEncoding:NSUTF8StringEncoding]);
}

static NSString *rc_str_from_mb(moonbit_bytes_t s) {
  int len = Moonbit_array_length(s);
  if (len <= 0) return @"";
  return [[NSString alloc] initWithBytes:s length:(NSUInteger)len encoding:NSUTF8StringEncoding] ?: @"";
}

void rc_post_json(NSDictionary *event) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
  if (data) mb_post("rc", (const char *)data.bytes, data.length, NULL, 0);
}

@interface RCMenuActions : NSObject
@end

@implementation RCMenuActions
- (void)trayItem:(NSMenuItem *)sender {
  if ([sender.representedObject isKindOfClass:[NSString class]]) {
    rc_post_json(@{@"do": @"menu", @"item": sender.representedObject});
  }
}

- (void)trayClick:(id)sender {
  NSEvent *ev = NSApp.currentEvent;
  if (ev.type == NSEventTypeRightMouseUp || (ev.modifierFlags & NSEventModifierFlagControl)) {
    NSMenu *menu = [sender menu];
    if (menu) [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, 0) inView:sender];
  } else {
    rc_post_json(@{@"do": @"menu", @"item": @"toggle-pill"});
  }
}
@end

static RCMenuActions *menuActions;

static void rc_reopen(void) {
  rc_post_json(@{@"do": @"menu", @"item": @"show-main"});
}

static BOOL is_headless(void) {
  const char *e = getenv("RECAPPI_HEADLESS");
  return e && e[0] && e[0] != '0';
}

int32_t rc_start(void) {
  mb_app_set_reopen(rc_reopen);
  [NSApplication sharedApplication];
  menuActions = [RCMenuActions new];
  if (is_headless()) return 0;

  statusItem = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
  NSImage *icon = [NSImage imageWithSystemSymbolName:@"waveform.circle" accessibilityDescription:@"Recappi"];
  icon.template = YES;
  statusItem.button.image = icon;
  statusItem.button.toolTip = @"Recappi Mini (Pion/Invar POC)";
  statusItem.button.target = menuActions;
  statusItem.button.action = @selector(trayClick:);
  [statusItem.button sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
  return statusItem != nil ? 1 : 0;
}

void rc_set_tray_recording(int32_t active) {
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!statusItem) return;
    NSString *sym = active ? @"record.circle.fill" : @"waveform.circle";
    NSImage *icon = [NSImage imageWithSystemSymbolName:sym accessibilityDescription:@"Recappi"];
    icon.template = !active;
    statusItem.button.image = icon;
    statusItem.button.contentTintColor = active ? [NSColor colorWithSRGBRed:0.204 green:0.827 blue:0.600 alpha:1.0] : nil;
  });
}

void rc_set_menu(moonbit_bytes_t spec) {
  NSString *text = rc_str_from_mb(spec);
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!statusItem) return;
    NSMenu *menu = [NSMenu new];
    menu.autoenablesItems = NO;
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
      if (line.length == 0) continue;
      if ([line isEqualToString:@"-"]) {
        [menu addItem:NSMenuItem.separatorItem];
        continue;
      }
      NSArray<NSString *> *parts = [line componentsSeparatedByString:@"\t"];
      if (parts.count < 2) continue;
      NSMenuItem *item = [menu addItemWithTitle:parts[1] action:@selector(trayItem:) keyEquivalent:@""];
      item.target = menuActions;
      item.representedObject = parts[0];
      if (parts.count > 2) {
        item.state = [parts[2] isEqualToString:@"c"] ? NSControlStateValueOn : NSControlStateValueOff;
        item.enabled = ![parts[2] isEqualToString:@"g"];
      }
    }
    statusItem.button.menu = menu;
  });
}

void rc_quit(void) {
  rc_audio_stop();
  if (statusItem) {
    [NSStatusBar.systemStatusBar removeStatusItem:statusItem];
    statusItem = nil;
  }
  [NSApp terminate:nil];
}

void rc_next_win_clear(void) {}

static NSView *mb_view_of(NSWindow *w) {
  for (NSView *sub in w.contentView.subviews) {
    if (sub.acceptsFirstResponder) return sub;
  }
  return w.contentView;
}

int32_t rc_setup_floating(int32_t wid, int32_t non_activating, int32_t exclude_capture) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w) return 0;
  mb_app_manage_window(wid);
  mb_app_window_clear(wid);
  w.styleMask = NSWindowStyleMaskBorderless;
  w.opaque = NO;
  w.backgroundColor = NSColor.clearColor;
  w.hasShadow = NO;
  w.level = NSFloatingWindowLevel;
  w.hidesOnDeactivate = NO;
  w.collectionBehavior =
      NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
  w.sharingType = exclude_capture ? NSWindowSharingNone : NSWindowSharingReadOnly;
  w.minSize = NSMakeSize(1, 1);
  if (!non_activating) {
    [w makeFirstResponder:mb_view_of(w)];
  }
  return 1;
}

void rc_place_window(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h, int32_t show, int32_t focus) {
  NSWindow *win = mb_app_window_of(wid);
  if (!win) return;
  NSScreen *s = win.screen ?: NSScreen.mainScreen;
  NSRect vf = s ? s.visibleFrame : NSMakeRect(0, 0, 1440, 900);
  CGFloat flippedY = NSMaxY(vf) - y - h;
  [win setFrame:NSMakeRect(NSMinX(vf) + x, flippedY, w, h) display:YES];
  if (show && focus) {
    [NSApp activateIgnoringOtherApps:YES];
    [win makeKeyAndOrderFront:nil];
    [win makeFirstResponder:mb_view_of(win)];
  } else if (show) {
    // orderFrontRegardless shows above active apps without stealing focus.
    [win orderFrontRegardless];
  }
}

void rc_place_preset(int32_t wid, int32_t preset, int32_t w, int32_t h, int32_t show) {
  NSWindow *win = mb_app_window_of(wid);
  if (!win) return;
  NSScreen *s = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
  NSRect vf = s ? s.visibleFrame : NSMakeRect(0, 0, 1440, 900);
  CGFloat x = NSMidX(vf) - w / 2.0;
  CGFloat y = NSMidY(vf) - h / 2.0;
  if (preset == 0) {
    y = NSMaxY(vf) - h - 20.0;
  } else if (preset == 1) {
    y = NSMinY(vf) + 32.0;
  }
  [win setFrame:NSMakeRect(floor(x), floor(y), w, h) display:YES];
  if (show) {
    if (preset == 2) {
      [NSApp activateIgnoringOtherApps:YES];
      [win makeKeyAndOrderFront:nil];
      [win makeFirstResponder:mb_view_of(win)];
    } else {
      [win orderFrontRegardless];
    }
  }
}

void rc_hide_window(int32_t wid) {
  NSWindow *win = mb_app_window_of(wid);
  if (win) [win orderOut:nil];
}

void rc_move_window(int32_t wid) {
  (void)wid;
  mb_host_window_drag();
}

void rc_let_close(int32_t wid) { (void)wid; }

void rc_invalidate(int32_t wid) {
  NSWindow *win = mb_app_window_of(wid);
  if (win) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [win.contentView setNeedsDisplay:YES];
    });
  }
}

int32_t rc_snap_window(int32_t wid, moonbit_bytes_t path) {
  NSString *outPath = rc_str_from_mb(path);
  if (wid == 0) {
    return mb_render_snapshot(outPath.UTF8String) ? 1 : 0;
  }
  NSWindow *win = mb_app_window_of(wid);
  if (!win || !win.contentView) return 0;
  NSView *v = win.contentView;
  NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
  if (!rep) return 0;
  [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
  NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
  if (!png) return 0;
  return [png writeToFile:outPath atomically:YES] ? 1 : 0;
}

int32_t rc_write_file(moonbit_bytes_t path, moonbit_bytes_t data) {
  NSString *outPath = rc_str_from_mb(path);
  NSString *dir = outPath.stringByDeletingLastPathComponent;
  if (dir.length > 0) {
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  }
  NSData *bytes = [NSData dataWithBytes:data length:(NSUInteger)Moonbit_array_length(data)];
  return [bytes writeToFile:outPath atomically:YES] ? 1 : 0;
}

moonbit_bytes_t rc_args(void) {
  NSArray *args = NSProcessInfo.processInfo.arguments;
  if (args.count <= 1) return rc_string(@"");
  return rc_string([[args subarrayWithRange:NSMakeRange(1, args.count - 1)] componentsJoinedByString:@"\n"]);
}

moonbit_bytes_t rc_platform_info(void) {
  NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
  NSString *json = [NSString stringWithFormat:
      @"{\"os\":\"macOS %ld.%ld\",\"arch\":\"arm64\",\"audioBackend\":\"CoreAudio Process Tap + AVAudioEngine\"}",
      (long)v.majorVersion, (long)v.minorVersion];
  return rc_string(json);
}

double rc_now_ms(void) {
  return NSProcessInfo.processInfo.systemUptime * 1000.0;
}

int64_t rc_epoch_ms(void) {
  return (int64_t)([[NSDate date] timeIntervalSince1970] * 1000.0);
}

moonbit_bytes_t rc_uuid(void) {
  return rc_string(NSUUID.UUID.UUIDString.lowercaseString);
}

moonbit_bytes_t rc_data_dir(void) {
  NSArray<NSString *> *paths = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES);
  NSString *base = paths.firstObject ?: [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support"];
  NSString *dir = [base stringByAppendingPathComponent:@"Recappi Mini"];
  [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  return rc_string(dir);
}

moonbit_bytes_t rc_read_file(moonbit_bytes_t path) {
  NSString *p = rc_str_from_mb(path);
  NSData *d = [NSData dataWithContentsOfFile:p];
  if (!d) return moonbit_make_bytes(0, 0);
  return rc_data(d);
}

int32_t rc_delete_file(moonbit_bytes_t path) {
  NSString *p = rc_str_from_mb(path);
  if (p.length == 0) return 0;
  return [NSFileManager.defaultManager removeItemAtPath:p error:nil] ? 1 : 0;
}

moonbit_bytes_t rc_list_dir(moonbit_bytes_t path) {
  NSString *p = rc_str_from_mb(path);
  NSArray<NSString *> *items = [NSFileManager.defaultManager contentsOfDirectoryAtPath:p error:nil];
  if (!items || items.count == 0) return rc_string(@"");
  NSArray<NSString *> *sorted = [items sortedArrayUsingSelector:@selector(compare:)];
  return rc_string([sorted componentsJoinedByString:@"\n"]);
}

int64_t rc_file_size(moonbit_bytes_t path) {
  NSString *p = rc_str_from_mb(path);
  NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:p error:nil];
  if (!attrs) return -1;
  return [attrs[NSFileSize] longLongValue];
}

void rc_open_url(moonbit_bytes_t url) {
  if (is_headless()) return;
  NSString *u = rc_str_from_mb(url);
  NSURL *ns = [NSURL URLWithString:u];
  if (ns) [NSWorkspace.sharedWorkspace openURL:ns];
}

void rc_reveal_path(moonbit_bytes_t path) {
  if (is_headless()) return;
  NSString *p = rc_str_from_mb(path);
  if (p.length > 0) {
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:p]]];
  }
}

void rc_copy_text(moonbit_bytes_t text) {
  if (is_headless()) return;
  NSString *t = rc_str_from_mb(text);
  NSPasteboard *pb = NSPasteboard.generalPasteboard;
  [pb clearContents];
  [pb setString:t forType:NSPasteboardTypeString];
}

static NSString *const kRecappiKeychainService = @"com.recappi.mini.pion";

moonbit_bytes_t rc_secret_get(moonbit_bytes_t key) {
  if (is_headless()) return rc_string(@"");
  NSString *k = rc_str_from_mb(key);
  if (k.length == 0) return rc_string(@"");
  NSDictionary *q = @{
    (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
    (__bridge id)kSecAttrService: kRecappiKeychainService,
    (__bridge id)kSecAttrAccount: k,
    (__bridge id)kSecReturnData: @YES,
    (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitOne,
  };
  CFTypeRef res = NULL;
  OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &res);
  if (st != errSecSuccess || !res) return rc_string(@"");
  NSData *d = (__bridge_transfer NSData *)res;
  return rc_data(d);
}

int32_t rc_secret_set(moonbit_bytes_t key, moonbit_bytes_t val) {
  if (is_headless()) return 1;
  NSString *k = rc_str_from_mb(key);
  if (k.length == 0) return 0;
  NSData *v = [NSData dataWithBytes:val length:(NSUInteger)Moonbit_array_length(val)];
  NSDictionary *base = @{
    (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
    (__bridge id)kSecAttrService: kRecappiKeychainService,
    (__bridge id)kSecAttrAccount: k,
  };
  SecItemDelete((__bridge CFDictionaryRef)base);
  NSMutableDictionary *add = [base mutableCopy];
  add[(__bridge id)kSecValueData] = v;
  add[(__bridge id)kSecAttrAccessible] = (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
  OSStatus st = SecItemAdd((__bridge CFDictionaryRef)add, NULL);
  return st == errSecSuccess ? 1 : 0;
}

void rc_secret_del(moonbit_bytes_t key) {
  if (is_headless()) return;
  NSString *k = rc_str_from_mb(key);
  if (k.length == 0) return;
  NSDictionary *base = @{
    (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
    (__bridge id)kSecAttrService: kRecappiKeychainService,
    (__bridge id)kSecAttrAccount: k,
  };
  SecItemDelete((__bridge CFDictionaryRef)base);
}
