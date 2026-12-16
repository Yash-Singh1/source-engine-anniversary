// Test-harness shim (DYLD_INSERT_LIBRARIES): the game process can never activate or take key focus.
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#import <Carbon/Carbon.h>
static void swz(Class c, SEL s, IMP imp) { Method m = class_getInstanceMethod(c, s); if (m) method_setImplementation(m, imp); }
static void noop_bool(id self, SEL _cmd, BOOL b) {}
static void noop(id self, SEL _cmd) {}
static BOOL no_opts(id self, SEL _cmd, NSUInteger o) { return NO; }
static BOOL set_policy(id self, SEL _cmd, NSInteger p) {
  static BOOL (*orig)(id, SEL, NSInteger);
  if (!orig) orig = (BOOL (*)(id, SEL, NSInteger))class_getMethodImplementation(objc_getMetaClass("NSObject"), @selector(description)); // unused
  return YES; // keep the default (non-regular) policy: no Dock icon, no activation
}
static void order_back(id self, SEL _cmd, id sender) { [(NSWindow *)self orderBack:sender]; }
static BOOL can_key(id self, SEL _cmd) { return NO; }

// Modal dialogs (engine Error(), asserts, SDL message boxes) activate the app. Tests log them and continue.
static NSModalResponse alert_runmodal(id self, SEL _cmd) {
  NSAlert *a = (NSAlert *)self;
  fprintf(stderr, "[nofocus] suppressed NSAlert: %s | %s\n", [[a messageText] UTF8String] ?: "", [[a informativeText] UTF8String] ?: "");
  return NSAlertFirstButtonReturn;
}
static NSModalResponse app_runmodal(id self, SEL _cmd, id window) {
  fprintf(stderr, "[nofocus] suppressed runModalForWindow\n");
  return NSModalResponseAbort;
}

// Test windows must be invisible to the user: fully transparent, click-through, below the desktop, and out of
// Cmd-Tab / Mission Control / window cycling. GL still renders into the backing store (engine jpeg captures).
static void (*orig_orderWindow)(id, SEL, NSWindowOrderingMode, NSInteger);
static void (*orig_setAlpha)(id, SEL, CGFloat);
static void (*orig_setLevel)(id, SEL, NSInteger);
static void (*orig_setIgnores)(id, SEL, BOOL);
static void (*orig_setCollection)(id, SEL, NSWindowCollectionBehavior);
static void nf_hide(NSWindow *w) {
  if (orig_setAlpha) orig_setAlpha(w, @selector(setAlphaValue:), 0.0);
  if (orig_setIgnores) orig_setIgnores(w, @selector(setIgnoresMouseEvents:), YES);
  if (orig_setLevel) orig_setLevel(w, @selector(setLevel:), kCGDesktopWindowLevel - 1);
  if (orig_setCollection) orig_setCollection(w, @selector(setCollectionBehavior:),
      NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorFullScreenNone);
  [w setHasShadow:NO];
  [w setExcludedFromWindowsMenu:YES];
}
static void nf_orderWindow(id self, SEL _cmd, NSWindowOrderingMode m, NSInteger rel) {
  nf_hide((NSWindow *)self);
  orig_orderWindow(self, _cmd, (m == NSWindowOut) ? NSWindowOut : NSWindowBelow, rel);
  nf_hide((NSWindow *)self);
}
static void nf_setAlpha(id self, SEL _cmd, CGFloat a) { orig_setAlpha(self, _cmd, 0.0); }
static void nf_setLevel(id self, SEL _cmd, NSInteger l) { orig_setLevel(self, _cmd, kCGDesktopWindowLevel - 1); }
static void nf_setIgnores(id self, SEL _cmd, BOOL b) { orig_setIgnores(self, _cmd, YES); }
static void nf_setCollection(id self, SEL _cmd, NSWindowCollectionBehavior b) {
  orig_setCollection(self, _cmd, NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorFullScreenNone);
}
static void nf_toggleFullScreen(id self, SEL _cmd, id sender) { fprintf(stderr, "[nofocus] suppressed toggleFullScreen\n"); }
static IMP nf_swap(Class c, SEL s, IMP imp) { Method m = class_getInstanceMethod(c, s); return m ? method_setImplementation(m, imp) : NULL; }
__attribute__((constructor)) static void nofocus_init(void) {
  swz([NSApplication class], @selector(activateIgnoringOtherApps:), (IMP)noop_bool);
  swz([NSApplication class], @selector(activate), (IMP)noop);
  swz([NSApplication class], @selector(setActivationPolicy:), (IMP)set_policy);
  swz([NSApplication class], @selector(unhide:), (IMP)order_back);
  swz([NSRunningApplication class], @selector(activateWithOptions:), (IMP)no_opts);
  swz([NSWindow class], @selector(makeKeyAndOrderFront:), (IMP)order_back);
  swz([NSWindow class], @selector(orderFront:), (IMP)order_back);
  swz([NSWindow class], @selector(orderFrontRegardless), (IMP)noop);
  swz([NSWindow class], @selector(makeKeyWindow), (IMP)noop);
  swz([NSWindow class], @selector(makeMainWindow), (IMP)noop);
  swz([NSWindow class], @selector(canBecomeKeyWindow), (IMP)can_key);
  swz([NSWindow class], @selector(canBecomeMainWindow), (IMP)can_key);
  swz([NSAlert class], @selector(runModal), (IMP)alert_runmodal);
  orig_orderWindow = (void (*)(id, SEL, NSWindowOrderingMode, NSInteger))nf_swap([NSWindow class], @selector(orderWindow:relativeTo:), (IMP)nf_orderWindow);
  orig_setAlpha = (void (*)(id, SEL, CGFloat))nf_swap([NSWindow class], @selector(setAlphaValue:), (IMP)nf_setAlpha);
  orig_setLevel = (void (*)(id, SEL, NSInteger))nf_swap([NSWindow class], @selector(setLevel:), (IMP)nf_setLevel);
  orig_setIgnores = (void (*)(id, SEL, BOOL))nf_swap([NSWindow class], @selector(setIgnoresMouseEvents:), (IMP)nf_setIgnores);
  orig_setCollection = (void (*)(id, SEL, NSWindowCollectionBehavior))nf_swap([NSWindow class], @selector(setCollectionBehavior:), (IMP)nf_setCollection);
  swz([NSWindow class], @selector(toggleFullScreen:), (IMP)nf_toggleFullScreen);
  swz([NSApplication class], @selector(runModalForWindow:), (IMP)app_runmodal);
}
// Carbon: plain executables call TransformProcessType to become foreground apps.
OSStatus my_TransformProcessType(const ProcessSerialNumber *psn, ProcessApplicationTransformState s) { return noErr; }
OSErr my_SetFrontProcess(const ProcessSerialNumber *psn) { return noErr; }
OSErr my_SetFrontProcessWithOptions(const ProcessSerialNumber *psn, OptionBits o) { return noErr; }
#define INTERPOSE(r, o) __attribute__((used)) static struct { const void *a, *b; } _ip_##o __attribute__((section("__DATA,__interpose"))) = { (const void *)r, (const void *)o };
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
INTERPOSE(my_TransformProcessType, TransformProcessType)
INTERPOSE(my_SetFrontProcess, SetFrontProcess)
INTERPOSE(my_SetFrontProcessWithOptions, SetFrontProcessWithOptions)

SInt32 my_CFUserNotificationDisplayAlert(CFTimeInterval t, CFOptionFlags f, CFURLRef i, CFURLRef s, CFURLRef l, CFStringRef h, CFStringRef m, CFStringRef d, CFStringRef a, CFStringRef o, CFOptionFlags *r) {
  char hb[512] = "", mb[1024] = "";
  if (h) CFStringGetCString(h, hb, sizeof(hb), kCFStringEncodingUTF8);
  if (m) CFStringGetCString(m, mb, sizeof(mb), kCFStringEncodingUTF8);
  fprintf(stderr, "[nofocus] suppressed CFUserNotification: %s | %s\n", hb, mb);
  if (r) *r = kCFUserNotificationDefaultResponse;
  return 0;
}
SInt32 my_CFUserNotificationDisplayNotice(CFTimeInterval t, CFOptionFlags f, CFURLRef i, CFURLRef s, CFURLRef l, CFStringRef h, CFStringRef m, CFStringRef d) {
  return my_CFUserNotificationDisplayAlert(t, f, i, s, l, h, m, d, NULL, NULL, NULL);
}
INTERPOSE(my_CFUserNotificationDisplayAlert, CFUserNotificationDisplayAlert)
INTERPOSE(my_CFUserNotificationDisplayNotice, CFUserNotificationDisplayNotice)
