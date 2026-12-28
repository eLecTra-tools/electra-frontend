// web_mac.m - The hidden browser of web.h on macOS: a WKWebView in a window shown only for sign-in
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include "web.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SETTLE 1.2   // seconds a page must stay put before it counts as where the browser stopped

static double now_s(void) { return [NSDate timeIntervalSinceReferenceDate]; }

// ELECTRA_DEBUG_WEB=1: what the hidden browser does, on stderr (addresses without their query,
// which can hold session tokens)
static void dbg(NSString *what, NSURL *url) {
    static int on = -1;
    if (on < 0) on = getenv("ELECTRA_DEBUG_WEB") != NULL;
    if (!on) return;
    fprintf(stderr, "web %.3f %s %s%s\n", fmod(now_s(), 1000), what.UTF8String, url && url.host ? url.host.UTF8String : "",
            url && url.path ? url.path.UTF8String : "");
}

@interface ElectraWeb : NSObject <WKNavigationDelegate, WKUIDelegate, NSWindowDelegate>
@property(strong) WKWebView *view;
@property(strong) NSWindow *window;
@property(strong) NSTimer *timer;
@property(copy) NSString *want, *js, *arg;
@property WebState state;
@property char *result;
@property double deadline, timeout, settledAt, scriptAt;
@property int reruns;
@property BOOL scripting, shown, maySignIn;
@property BOOL placed;                    // the sign-in window has a remembered frame
@property(strong) NSMutableArray<NSArray<NSString *> *> *hops;
@property(strong) NSMutableSet<NSString *> *hopped;   // hops taken in this task (never twice)
@property(copy) NSString *sessionFile;
@property(strong) NSArray<NSString *> *sessionDomains;
@property BOOL restoring;                 // putting saved session cookies back: tasks wait
@property(copy) NSString *pendingURL;     // a task's page, opened once restoring is done
@property BOOL pending;
@end

@implementation ElectraWeb

- (instancetype)init {
    if (!(self = [super init])) return nil;
    WKWebViewConfiguration *cfg = [WKWebViewConfiguration new];
    cfg.websiteDataStore = [WKWebsiteDataStore defaultDataStore];   // cookies kept between runs
    cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeAll;   // no sound from players
    cfg.applicationNameForUserAgent = @"Version/18.0 Safari/605.1.15";   // sites expect Safari, not "a web view"
    // Wide enough for the sign-in pages' desktop layout, where the QR code (for the CIE / SPID / Polimi
    // app) shows beside the form without scrolling; at most 90% of the screen
    NSRect screen = NSScreen.mainScreen ? NSScreen.mainScreen.visibleFrame : NSMakeRect(0, 0, 1280, 800);
    NSRect frame = NSMakeRect(0, 0, fmin(1100, floor(screen.size.width * 0.9)), fmin(860, floor(screen.size.height * 0.9)));
    _view = [[WKWebView alloc] initWithFrame:frame configuration:cfg];
    _view.navigationDelegate = self;
    _view.UIDelegate = self;
    _window = [[NSWindow alloc] initWithContentRect:frame
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.title = @"eLecTra – Sign in";
    _window.releasedWhenClosed = NO;
    _window.delegate = self;
    _window.contentView = _view;
    _window.contentMinSize = NSMakeSize(480, 560);
    // a size and place the user chose are kept (also across restarts); centered until then
    _placed = [_window setFrameUsingName:@"eLecTraSignIn"];
    [_window setFrameAutosaveName:@"eLecTraSignIn"];
    _state = WEB_IDLE;
    _hops = [NSMutableArray new];
    _hopped = [NSMutableSet new];
    return self;
}

- (void)finish:(WebState)st message:(NSString *)msg {
    if (self.state != WEB_BUSY) return;
    dbg([NSString stringWithFormat:@"finish %d %@ at", st, st == WEB_DONE ? [NSString stringWithFormat:@"(%lu chars)", (unsigned long)msg.length] : msg], self.view.URL);
    if (st != WEB_DONE) [self.view stopLoading];
    [self.timer invalidate];
    self.timer = nil;
    self.scripting = NO;
    [self hideWindow];
    free(self.result);
    self.result = strdup(msg ? msg.UTF8String : "");
    self.state = st;
    if (st == WEB_DONE) [self saveSessions:NO];
}

// ---- the sign-in window

- (void)showWindow {
    if (self.shown) return;
    self.shown = YES;
    if (!self.placed) {   // the first time only: afterwards it opens where the user left it
        [self.window center];
        self.placed = YES;
    }
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)hideWindow {
    if (!self.shown) return;
    self.shown = NO;
    [self.window orderOut:nil];
    for (NSWindow *w in NSApp.windows) {   // back to the app's own window
        if (w != self.window && w.visible) {
            [w makeKeyAndOrderFront:nil];
            break;
        }
    }
    self.deadline = now_s() + self.timeout;   // the user's time doesn't count
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    [self finish:WEB_FAILED message:@WEB_CANCELLED];
    [self.window orderOut:nil];
    self.shown = NO;
    return NO;
}

// ---- progress

// Host and path only: sign-in hops carry the target page in their query
- (BOOL)atWantedPage {
    NSURL *u = self.view.URL;
    if (!u.host) return NO;
    NSString *url = [NSString stringWithFormat:@"%@%@", u.host, u.path ?: @""];
    return [url rangeOfString:self.want].location != NSNotFound;
}

// Where users type credentials: Polimi's login, Webex's e-mail step, SPID and CIE providers
static BOOL is_login_page(NSURL *url) {
    NSString *s = [NSString stringWithFormat:@"%@%@", url.host ?: @"", url.path ?: @""].lowercaseString;
    for (NSString *k in @[ @"aunicalogin", @"idbroker", @"/idb/", @"login", @"auth", @"idp", @"sso", @"spid", @"cie", @"saml" ])
        if ([s rangeOfString:k].location != NSNotFound) return YES;
    return NO;
}

- (void)runScript {
    if (self.scripting) return;
    self.scripting = YES;
    self.scriptAt = now_s();
    dbg(@"script in", self.view.URL);
    [self hideWindow];
    NSString *startedOn = self.view.URL.absoluteString ?: @"";
    [self.view callAsyncJavaScript:self.js
                         arguments:@{ @"arg" : self.arg ?: @"" }
                           inFrame:nil
                    inContentWorld:WKContentWorld.pageWorld
                 completionHandler:^(id value, NSError *error) {
                     if (self.state != WEB_BUSY || !self.scripting) return;   // given up on (watchdog)
                     dbg(error ? @"script failed in" : @"script done in", self.view.URL);
                     // The page moved on while the script ran (a redirect, the site rewriting its address):
                     // run it again in the new page, a few times at most
                     BOOL moved = self.view.loading || ![self.view.URL.absoluteString ?: @"" isEqualToString:startedOn];
                     if (error && moved && self.reruns < 3) {
                         self.reruns++;
                         self.scripting = NO;
                         return;
                     }
                     if (error) {
                         NSString *m = error.userInfo[@"WKJavaScriptExceptionMessage"] ?: error.localizedDescription;
                         [self finish:WEB_FAILED message:m];
                     } else {
                         [self finish:WEB_DONE message:[value isKindOfClass:NSString.class] ? value : (value ? [value description] : @"")];
                     }
                 }];
}

- (void)tick:(NSTimer *)t {
    if (self.state != WEB_BUSY) return;
    if (self.scripting) {
        // A page that navigates away can drop the script without ever answering
        if (now_s() > self.deadline) [self finish:WEB_FAILED message:@"The page did not answer"];
        else if (now_s() - self.scriptAt > 12 && self.reruns < 3) {
            dbg(@"script lost, again in", self.view.URL);
            self.reruns++;
            self.scripting = NO;
        }
        return;
    }
    if (!self.view.loading && [self atWantedPage]) {
        if (now_s() - self.scriptAt > 0.5) [self runScript];   // not again at once after an interrupted run
        return;
    }
    if (self.shown) return;   // the user is signing in: no time limit
    double now = now_s();
    if (!self.view.loading && self.settledAt > 0 && now - self.settledAt > SETTLE) {
        NSString *here = [NSString stringWithFormat:@"%@%@", self.view.URL.host ?: @"", self.view.URL.path ?: @""];
        for (NSArray<NSString *> *h in self.hops) {
            if ([here rangeOfString:h[0]].location == NSNotFound || [self.hopped containsObject:h[0]]) continue;
            [self.hopped addObject:h[0]];
            self.settledAt = 0;
            [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:h[1]]]];
            return;
        }
        if (is_login_page(self.view.URL)) {
            if (!self.maySignIn) [self finish:WEB_SIGN_IN message:@"Sign-in needed"];
            else [self showWindow];
            return;
        }
    }
    if (now > self.deadline) {
        NSString *host = self.view.URL.host ?: @"the site";
        [self finish:WEB_FAILED message:[NSString stringWithFormat:@"%@ did not answer in time", host]];
    }
}

- (void)start:(NSString *)url {
    self.state = WEB_BUSY;
    self.scripting = NO;
    [self.hopped removeAllObjects];
    self.reruns = 0;
    self.scriptAt = 0;
    self.settledAt = 0;
    self.deadline = now_s() + self.timeout;
    self.timer = [NSTimer timerWithTimeInterval:0.2 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.timer forMode:NSRunLoopCommonModes];
    if (self.restoring) {
        self.pending = YES;
        self.pendingURL = url;
        return;
    }
    if (url) [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:url]]];
    else self.settledAt = now_s();
}

// ---- session cookies across runs

- (BOOL)keeps:(NSHTTPCookie *)c {
    for (NSString *d in self.sessionDomains)
        if ([c.domain hasSuffix:d]) return YES;
    return NO;
}

- (void)restoreSessions {
    NSData *data = [NSData dataWithContentsOfFile:self.sessionFile];
    NSSet *classes = [NSSet setWithObjects:NSArray.class, NSDictionary.class, NSString.class, NSNumber.class, NSDate.class, NSURL.class, nil];
    NSArray *saved = data ? [NSKeyedUnarchiver unarchivedObjectOfClasses:classes fromData:data error:nil] : nil;
    if (![saved isKindOfClass:NSArray.class] || !saved.count) return;
    self.restoring = YES;
    WKHTTPCookieStore *store = self.view.configuration.websiteDataStore.httpCookieStore;
    dispatch_group_t group = dispatch_group_create();
    for (NSDictionary *props in saved) {
        NSHTTPCookie *c = [props isKindOfClass:NSDictionary.class] ? [NSHTTPCookie cookieWithProperties:props] : nil;
        if (!c) continue;
        dispatch_group_enter(group);
        [store setCookie:c completionHandler:^{ dispatch_group_leave(group); }];
    }
    dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        self.restoring = NO;
        dbg([NSString stringWithFormat:@"restored %lu session cookies", (unsigned long)saved.count], nil);
        if (self.pending) {
            self.pending = NO;
            NSString *url = self.pendingURL;
            self.deadline = now_s() + self.timeout;
            if (url) [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:url]]];
            else self.settledAt = now_s();
        }
    });
}

- (void)saveSessions:(BOOL)wait {
    if (!self.sessionFile || self.restoring) return;
    __block BOOL done = NO;
    NSString *file = self.sessionFile;
    [self.view.configuration.websiteDataStore.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
        NSMutableArray *keep = [NSMutableArray new];
        for (NSHTTPCookie *c in cookies)   // persistent cookies are already on disk; these would be lost
            if (c.sessionOnly && [self keeps:c] && c.properties) [keep addObject:c.properties];
        NSData *data = [NSKeyedArchiver archivedDataWithRootObject:keep requiringSecureCoding:NO error:nil];
        if (data) {
            [NSFileManager.defaultManager createFileAtPath:file contents:data attributes:@{ NSFilePosixPermissions : @0600 }];
            [NSFileManager.defaultManager setAttributes:@{ NSFilePosixPermissions : @0600 } ofItemAtPath:file error:nil];
        }
        dbg([NSString stringWithFormat:@"saved %lu session cookies", (unsigned long)keep.count], nil);
        done = YES;
    }];
    // quitting: wait for the cookie store (it answers on the main run loop)
    for (int i = 0; wait && !done && i < 100; i++) [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
}

// ---- WKNavigationDelegate / WKUIDelegate

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
    self.settledAt = 0;
    dbg(@"load", webView.URL);
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    self.settledAt = now_s();
    dbg(@"loaded", webView.URL);
    if (self.state == WEB_BUSY && !self.scripting && [self atWantedPage] && now_s() - self.scriptAt > 0.5) [self runScript];
}

- (void)failed:(NSError *)error {
    if (self.state != WEB_BUSY || self.scripting) return;
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled) return;   // a redirect replaced it
    if ([error.domain isEqualToString:@"WebKitErrorDomain"] && error.code == 102) return;   // frame load interrupted (downloads)
    if (self.shown) return;   // the user sees the page and can retry
    [self finish:WEB_FAILED message:error.localizedDescription];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error { [self failed:error]; }
- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error { [self failed:error]; }

// Links that want a new window (some identity providers) open in the same view
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
      forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    if (action.request.URL) [webView loadRequest:action.request];
    return nil;
}

@end

static ElectraWeb *W;

/* ---------------------------------------------------------------- downloads */

@interface ElectraDownload : NSObject <WKDownloadDelegate>
@property int handle;
@property(copy) NSString *path;
@property(strong) WKDownload *download;
@property WebState state;
@property(copy) NSString *message;
@end

@implementation ElectraDownload

- (NSString *)partial { return [self.path stringByAppendingString:@".download"]; }

- (void)download:(WKDownload *)download decideDestinationUsingResponse:(NSURLResponse *)response
    suggestedFilename:(NSString *)suggestedFilename completionHandler:(void (^)(NSURL *))completionHandler {
    NSInteger status = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)response).statusCode : 200;
    BOOL html = [response.MIMEType isEqualToString:@"text/html"] && ![self.path.pathExtension.lowercaseString hasPrefix:@"htm"];
    if (status >= 400 || html) {   // an error page, or a sign-in page instead of the file
        self.state = WEB_FAILED;
        self.message = status >= 400 ? [NSString stringWithFormat:@"the server answered %ld", (long)status] : @"sign-in needed";
        completionHandler(nil);
        return;
    }
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm createDirectoryAtPath:self.path.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    [fm removeItemAtPath:[self partial] error:nil];
    completionHandler([NSURL fileURLWithPath:[self partial]]);
}

- (void)downloadDidFinish:(WKDownload *)download {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSError *err = nil;
    [fm removeItemAtPath:self.path error:nil];
    if ([fm moveItemAtPath:[self partial] toPath:self.path error:&err]) self.state = WEB_DONE;
    else {
        self.state = WEB_FAILED;
        self.message = err.localizedDescription;
    }
}

- (void)download:(WKDownload *)download didFailWithError:(NSError *)error resumeData:(NSData *)resumeData {
    [NSFileManager.defaultManager removeItemAtPath:[self partial] error:nil];
    if (self.state == WEB_BUSY) {
        self.state = WEB_FAILED;
        self.message = error.localizedDescription;
    }
}

@end

static NSMutableDictionary<NSNumber *, ElectraDownload *> *downloads;

int web_download(const char *url, const char *path) {
    if (!W) W = [ElectraWeb new];
    if (!downloads) downloads = [NSMutableDictionary new];
    NSURL *u = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
    if (!u) return 0;
    static int next;
    ElectraDownload *d = [ElectraDownload new];
    d.handle = ++next;
    d.path = [NSString stringWithUTF8String:path];
    d.state = WEB_BUSY;
    downloads[@(d.handle)] = d;
    [W.view startDownloadUsingRequest:[NSURLRequest requestWithURL:u] completionHandler:^(WKDownload *download) {
        if (d.state != WEB_BUSY) {   // stopped before it began
            [download cancel:^(NSData *resumeData) {}];
            return;
        }
        download.delegate = d;
        d.download = download;
    }];
    return d.handle;
}

WebState web_download_poll(int handle, double *progress, char *msg, int msglen) {
    ElectraDownload *d = downloads[@(handle)];
    if (!d) {
        snprintf(msg, msglen, "unknown download");
        return WEB_FAILED;
    }
    NSProgress *p = d.download.progress;
    *progress = p && p.totalUnitCount > 0 ? p.fractionCompleted : -1;
    if (d.state == WEB_BUSY) return WEB_BUSY;
    snprintf(msg, msglen, "%s", d.message ? d.message.UTF8String : "");
    [downloads removeObjectForKey:@(handle)];
    return d.state;
}

void web_download_cancel(int handle) {
    ElectraDownload *d = downloads[@(handle)];
    if (!d) return;
    d.state = WEB_FAILED;
    NSString *partial = [d partial];
    [d.download cancel:^(NSData *resumeData) { [NSFileManager.defaultManager removeItemAtPath:partial error:nil]; }];
    [downloads removeObjectForKey:@(handle)];
}

bool web_supported(void) { return true; }

bool web_start(const char *url, const char *want, const char *js, const char *arg, bool may_sign_in, double timeout) {
    if (!W) W = [ElectraWeb new];
    if (W.state == WEB_BUSY) return false;
    W.want = [NSString stringWithUTF8String:want];
    W.js = [NSString stringWithUTF8String:js];
    W.arg = arg ? [NSString stringWithUTF8String:arg] : @"";
    W.timeout = timeout;
    W.maySignIn = may_sign_in;
    [W start:url ? [NSString stringWithUTF8String:url] : nil];
    return true;
}

WebState web_poll(char **result) {
    if (!W) return WEB_IDLE;
    WebState st = W.state;
    if (st == WEB_DONE || st == WEB_FAILED || st == WEB_SIGN_IN) {
        *result = W.result;
        W.result = NULL;
        W.state = WEB_IDLE;
    }
    return st;
}

bool web_signing_in(void) { return W && W.shown; }

void web_keep_sessions(const char *path, const char *domains) {
    if (!W) W = [ElectraWeb new];
    W.sessionFile = [NSString stringWithUTF8String:path];
    W.sessionDomains = [[NSString stringWithUTF8String:domains] componentsSeparatedByString:@","];
    [W restoreSessions];
}

void web_save_sessions(void) {
    if (W) [W saveSessions:YES];
}

void web_add_hop(const char *from, const char *to) {
    if (!W) W = [ElectraWeb new];
    [W.hops addObject:@[ [NSString stringWithUTF8String:from], [NSString stringWithUTF8String:to] ]];
}

bool web_at(const char *want) {
    return W && W.state == WEB_IDLE && !W.view.loading && W.view.URL &&
           [W.view.URL.absoluteString rangeOfString:[NSString stringWithUTF8String:want]].location != NSNotFound;
}

void web_blank(void) {
    if (W && W.state != WEB_BUSY) [W.view loadHTMLString:@"" baseURL:nil];
}

void web_cancel(void) {
    if (W) [W finish:WEB_FAILED message:@"Cancelled"];
}

void web_sign_out(void) {
    web_cancel();
    char *ignored = NULL;
    web_poll(&ignored);
    free(ignored);
    if (W.sessionFile) [NSFileManager.defaultManager removeItemAtPath:W.sessionFile error:nil];
    WKWebsiteDataStore *store = [WKWebsiteDataStore defaultDataStore];
    [store removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes] modifiedSince:[NSDate distantPast] completionHandler:^{}];
    if (W) [W.view loadHTMLString:@"" baseURL:nil];
}
