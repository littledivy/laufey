// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#import <Cocoa/Cocoa.h>
#import <UserNotifications/UserNotifications.h>
#import <WebKit/WebKit.h>

#include "runtime_loader.h"
#include "laufey_backend_common.h"
#include "laufey_json.h"
#include "init_script.h"

#include <atomic>
#include <map>
#include <mutex>

@class LaufeyScriptMessageHandler;
@class LaufeyWindowDelegate;
@class LaufeyUIDelegate;
@class LaufeyNavigationDelegate;

// Defined in main_mac.mm — appends a default Edit submenu (Cut/Copy/Paste/
// Select All/Undo/Redo) to the given menubar if no submenu in the tree
// already exposes -copy:. Cmd+C/V on macOS dispatch via the main menu, so
// this has to be present for them to work at all.
extern void EnsureEditMenu(NSMenu* menubar);

// Per-window state
struct MacWindowState {
  uint32_t window_id;
  NSWindow* window;
  WKWebView* webview;
  LaufeyScriptMessageHandler* message_handler;
  LaufeyWindowDelegate* window_delegate;
  id focus_observer;
  id blur_observer;
  id resize_observer;
  id move_observer;
  NSMenu* menu = nil;  // per-window menu (nil = no custom menu)
  LaufeyUIDelegate* ui_delegate;
  LaufeyNavigationDelegate* navigation_delegate;
  id title_observer = nil;  // KVO observer mirroring document.title
  // While click passthrough is active, keep feeding this window's mouse
  // events from the global (other-app) monitors.
  bool click_passthrough_forward = false;
};

class WKWebViewBackend : public LaufeyBackend {
 public:
  WKWebViewBackend();
  ~WKWebViewBackend() override;

  void CreateWindow(uint32_t window_id, int width, int height) override;
  void CreateWindowEx(uint32_t window_id, int width, int height,
                      uint32_t flags) override;
  void CloseWindow(uint32_t window_id) override;

  void Navigate(uint32_t window_id, const std::string& url) override;
  void OpenExternalURL(const std::string& url) override;
  void SetTitle(uint32_t window_id, const std::string& title) override;
  void ExecuteJs(uint32_t window_id, const std::string& script,
                 laufey_js_result_fn callback, void* callback_data) override;
  void Quit() override;
  void SetWindowSize(uint32_t window_id, int width, int height) override;
  void GetWindowSize(uint32_t window_id, int* width, int* height) override;
  void SetWindowPosition(uint32_t window_id, int x, int y) override;
  void GetWindowPosition(uint32_t window_id, int* x, int* y) override;
  void SetResizable(uint32_t window_id, bool resizable) override;
  bool IsResizable(uint32_t window_id) override;
  void SetAlwaysOnTop(uint32_t window_id, bool always_on_top) override;
  bool IsAlwaysOnTop(uint32_t window_id) override;
  void SetWindowOpacity(uint32_t window_id, double opacity) override;
  double GetWindowOpacity(uint32_t window_id) override;
  void SetClickPassthrough(uint32_t window_id, bool enabled) override;
  bool IsClickPassthrough(uint32_t window_id) override;
  void SetClickPassthroughForward(uint32_t window_id, bool forward) override;
  bool IsClickPassthroughForward(uint32_t window_id) override;
  bool IsVisible(uint32_t window_id) override;
  void Show(uint32_t window_id) override;
  void Hide(uint32_t window_id) override;
  void Focus(uint32_t window_id) override;
  void PostUiTask(void (*task)(void*), void* data) override;

  void InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                        laufey::ValuePtr args) override;
  void ReleaseJsCallback(uint32_t window_id, uint64_t callback_id) override;
  void RespondToJsCall(uint32_t window_id, uint64_t call_id,
                       laufey::ValuePtr result,
                       laufey::ValuePtr error) override;

  void Run() override;

  void SetApplicationMenu(uint32_t window_id, laufey_value_t* menu_template,
                          const laufey_backend_api_t* api,
                          laufey_menu_click_fn on_click,
                          void* on_click_data) override;

  void ShowContextMenu(uint32_t window_id, int x, int y,
                       laufey_value_t* menu_template,
                       const laufey_backend_api_t* api,
                       laufey_menu_click_fn on_click,
                       void* on_click_data) override;

  void OpenDevTools(uint32_t window_id) override;

  void PrintToPdf(uint32_t window_id, laufey_pdf_result_fn callback,
                  void* callback_data) override;

  int ShowDialog(uint32_t window_id, int dialog_type, const std::string& title,
                 const std::string& message, const std::string& default_value,
                 char** out_input_value) override;

  char* ReadClipboardText() override {
    return laufey_common::ClipboardReadTextMac();
  }
  void WriteClipboardText(const std::string& text) override {
    laufey_common::ClipboardWriteTextMac(text);
  }

  void SetDockBadge(const char* badge_or_null) override;
  void BounceDock(int type) override;
  void SetDockMenu(laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetDockVisible(bool visible) override;
  void SetDockReopenHandler(laufey_dock_reopen_fn handler,
                            void* user_data) override;

  uint32_t CreateTrayIcon() override;
  void DestroyTrayIcon(uint32_t tray_id) override;
  void SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                   size_t len) override;
  void SetTrayTooltip(uint32_t tray_id, const char* tooltip_or_null) override;
  void SetTrayMenu(uint32_t tray_id, laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetTrayClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                           void* user_data) override;
  void SetTrayDoubleClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                                 void* user_data) override;
  void SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                       size_t len) override;
  bool GetTrayIconBounds(uint32_t tray_id, int* x, int* y, int* width,
                         int* height) override;

  uint32_t ShowNotification(laufey_value_t* options,
                            const laufey_backend_api_t* api,
                            laufey_notification_event_fn on_event,
                            void* user_data) override;
  void CloseNotification(uint32_t notification_id) override;

  void QueryPermission(int kind, laufey_permission_callback_fn cb,
                       void* user_data) override;
  void RequestPermission(int kind, laufey_permission_callback_fn cb,
                         void* user_data) override;

  void HandleJsMessage(uint32_t window_id, uint64_t call_id,
                       const std::string& method, laufey::ValuePtr args);

  // Called from the window delegate's windowWillClose: when AppKit closes
  // the NSWindow directly (windowShouldClose: returned YES because no
  // close-requested handler deferred). CloseWindow() never reaches this —
  // it detaches the delegate (via RemoveWindowState) before [window close].
  void OnWindowClosedByUser(uint32_t window_id);

 private:
  MacWindowState* GetWindow(uint32_t window_id);
  void RemoveWindowState(uint32_t window_id);
  void InstallGlobalMonitors();
  void RemoveGlobalMonitors();
  // Install / remove the other-app (forwarding) monitors depending on
  // whether any window currently wants click-passthrough forwarding.
  // Main thread only.
  void UpdateForwardMonitors();
  // Frontmost visible window with passthrough + forwarding active whose
  // frame contains `screen_point`, or 0. Fills `out_win` on a hit.
  // Main thread only.
  uint32_t ForwardTargetAt(NSPoint screen_point, NSWindow** out_win);

  std::map<uint32_t, MacWindowState> windows_;
  std::mutex windows_mutex_;

  // Global event monitors (installed once)
  id keyboard_monitor_ = nil;
  id mouse_monitor_ = nil;
  id mouse_move_monitor_ = nil;
  id scroll_monitor_ = nil;
  bool monitors_installed_ = false;

  // Forwarding monitors: NSEvent *global* monitors that observe mouse events
  // delivered to OTHER applications — which is what a passthrough window's
  // events become. Installed only while at least one window has forwarding
  // enabled, removed when the last one turns it off.
  id forward_mouse_monitor_ = nil;
  id forward_mouse_move_monitor_ = nil;
  id forward_scroll_monitor_ = nil;
};

// NSWindow → laufey_id mapping for event routing
static std::map<void*, uint32_t> g_nswindow_to_laufey_id;
static std::mutex g_nswindow_mutex;

static uint32_t LaufeyIdForNSWindow(NSWindow* win) {
  if (!win)
    return 0;
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  auto it = g_nswindow_to_laufey_id.find((__bridge void*)win);
  return it != g_nswindow_to_laufey_id.end() ? it->second : 0;
}

static void RegisterNSWindow(NSWindow* win, uint32_t window_id) {
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  g_nswindow_to_laufey_id[(__bridge void*)win] = window_id;
}

static void UnregisterNSWindow(NSWindow* win) {
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  g_nswindow_to_laufey_id.erase((__bridge void*)win);
}

// A borderless NSWindow returns NO from
// -canBecomeKeyWindow/-canBecomeMainWindow by default, so a frameless window
// never takes key focus and its WKWebView never becomes first responder —
// killing all keyboard and mouse input. This subclass forces both to YES so
// frameless windows behave like normal ones.
@interface LaufeyKeyableWindow : NSWindow
@end

@implementation LaufeyKeyableWindow
- (BOOL)canBecomeKeyWindow {
  return YES;
}
- (BOOL)canBecomeMainWindow {
  return YES;
}
@end

@interface LaufeyScriptMessageHandler : NSObject <WKScriptMessageHandler>
@property(nonatomic, assign) WKWebViewBackend* backend;
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyScriptMessageHandler

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message {
  if (![message.name isEqualToString:@"laufey"])
    return;

  if (![message.body isKindOfClass:[NSDictionary class]])
    return;

  NSDictionary* body = (NSDictionary*)message.body;

  NSNumber* callIdNum = body[@"callId"];
  NSString* method = body[@"method"];
  id argsJson = body[@"args"];

  if (!callIdNum || !method)
    return;

  uint64_t call_id = [callIdNum unsignedLongLongValue];
  std::string methodStr = [method UTF8String];

  laufey::ValuePtr args = laufey::Value::List();
  if ([argsJson isKindOfClass:[NSArray class]]) {
    NSArray* argsArray = (NSArray*)argsJson;
    NSError* error = nil;
    NSData* jsonData = [NSJSONSerialization dataWithJSONObject:argsArray
                                                       options:0
                                                         error:&error];
    if (jsonData) {
      NSString* jsonStr = [[NSString alloc] initWithData:jsonData
                                                encoding:NSUTF8StringEncoding];
      args = json::ParseJson([jsonStr UTF8String]);
    }
  }

  if (self.backend) {
    self.backend->HandleJsMessage(self.windowId, call_id, methodStr, args);
  }
}

@end

// --- Custom app:// scheme handling (in-process transport) ---

// Exchange wrapping a WKURLSchemeTask. WKURLSchemeTask methods must be invoked
// on the main thread, so each response step hops there; a `stopped_` flag
// (set from -stopURLSchemeTask:) prevents messaging an already-cancelled task.
class MacSchemeExchange : public SchemeExchangeBase {
 public:
  MacSchemeExchange(id<WKURLSchemeTask> task, NSData* body)
      : task_(task), body_(body) {}

  intptr_t ReadRequestBody(uint8_t* buf, size_t cap) override {
    if (cap == 0 || !body_)
      return 0;
    size_t total = body_.length;
    if (cursor_ >= total)
      return 0;
    size_t n = std::min(cap, total - cursor_);
    memcpy(buf, static_cast<const uint8_t*>(body_.bytes) + cursor_, n);
    cursor_ += n;
    return static_cast<intptr_t>(n);
  }

  void Begin(int status, const char* headers, size_t headers_len) override {
    auto pairs = LaufeyParseFlatHeaders(headers, headers_len);
    NSMutableDictionary* hdr = [NSMutableDictionary dictionary];
    for (const auto& [k, v] : pairs)
      hdr[@(k.c_str())] = @(v.c_str());
    NSURL* url = task_.request.URL;
    id<WKURLSchemeTask> task = task_;
    std::atomic<bool>* stopped = &stopped_;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (stopped->load())
        return;
      NSHTTPURLResponse* resp =
          [[NSHTTPURLResponse alloc] initWithURL:url
                                      statusCode:status
                                     HTTPVersion:@"HTTP/1.1"
                                    headerFields:hdr];
      @try {
        [task didReceiveResponse:resp];
      } @catch (...) {
      }
    });
  }

  intptr_t WriteResponse(const uint8_t* buf, size_t len) override {
    if (stopped_.load())
      return -1;
    NSData* data = [NSData dataWithBytes:buf length:len];
    id<WKURLSchemeTask> task = task_;
    std::atomic<bool>* stopped = &stopped_;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (stopped->load())
        return;
      @try {
        [task didReceiveData:data];
      } @catch (...) {
      }
    });
    return static_cast<intptr_t>(len);
  }

  void Finish() override {
    id<WKURLSchemeTask> task = task_;
    std::atomic<bool>* stopped = &stopped_;
    MacSchemeExchange* self = this;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!stopped->load()) {
        @try {
          [task didFinish];
        } @catch (...) {
        }
      }
      delete self;
    });
  }

  void MarkStopped() {
    stopped_.store(true);
  }

 private:
  id<WKURLSchemeTask> task_;
  NSData* body_;
  size_t cursor_ = 0;
  std::atomic<bool> stopped_{false};
};

@interface LaufeyURLSchemeHandler : NSObject <WKURLSchemeHandler>
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyURLSchemeHandler {
  std::map<void*, MacSchemeExchange*> _tasks;
  std::mutex _mutex;
}

- (void)webView:(WKWebView*)webView
    startURLSchemeTask:(id<WKURLSchemeTask>)task {
  NSURLRequest* req = task.request;
  std::string method =
      req.HTTPMethod ? std::string(req.HTTPMethod.UTF8String) : "GET";
  std::string url = req.URL.absoluteString.UTF8String;
  std::vector<std::pair<std::string, std::string>> headers;
  NSDictionary<NSString*, NSString*>* fields = req.allHTTPHeaderFields;
  for (NSString* key in fields) {
    headers.emplace_back(key.UTF8String, fields[key].UTF8String);
  }
  std::string flat = LaufeyFlattenHeaders(headers);

  // Note: WKURLSchemeHandler does not expose the request body for all request
  // kinds (a long-standing WebKit limitation); HTTPBody is forwarded when
  // present.
  MacSchemeExchange* exchange = new MacSchemeExchange(task, req.HTTPBody);
  {
    std::lock_guard<std::mutex> lock(_mutex);
    _tasks[(__bridge void*)task] = exchange;
  }
  RuntimeLoader::GetInstance()->DispatchSchemeRequest(self.windowId, exchange,
                                                      method, url, flat);
}

- (void)webView:(WKWebView*)webView
    stopURLSchemeTask:(id<WKURLSchemeTask>)task {
  std::lock_guard<std::mutex> lock(_mutex);
  auto it = _tasks.find((__bridge void*)task);
  if (it != _tasks.end()) {
    it->second->MarkStopped();
    _tasks.erase(it);
  }
}

@end

@interface LaufeyUIDelegate : NSObject <WKUIDelegate>
@end

@implementation LaufeyUIDelegate

// `target="_blank"` and `window.open()` request a new browsing context, which
// the Navigation API interceptor never sees. WKWebView has no popup support, so
// route http(s) destinations to the OS browser and create no new webview.
- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)navigationAction
                    windowFeatures:(WKWindowFeatures*)windowFeatures {
  NSURL* url = navigationAction.request.URL;
  if (url && ([url.scheme isEqualToString:@"http"] ||
              [url.scheme isEqualToString:@"https"])) {
    [[NSWorkspace sharedWorkspace] openURL:url];
  }
  return nil;
}

- (void)webView:(WKWebView*)webView
    runJavaScriptAlertPanelWithMessage:(NSString*)message
                      initiatedByFrame:(WKFrameInfo*)frame
                     completionHandler:(void (^)(void))completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:message];
  [alert addButtonWithTitle:@"OK"];
  [alert setAlertStyle:NSAlertStyleInformational];
  [alert runModal];
  completionHandler();
}

- (void)webView:(WKWebView*)webView
    runJavaScriptConfirmPanelWithMessage:(NSString*)message
                        initiatedByFrame:(WKFrameInfo*)frame
                       completionHandler:
                           (void (^)(BOOL result))completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:message];
  [alert addButtonWithTitle:@"OK"];
  [alert addButtonWithTitle:@"Cancel"];
  [alert setAlertStyle:NSAlertStyleInformational];
  NSModalResponse response = [alert runModal];
  completionHandler(response == NSAlertFirstButtonReturn);
}

- (void)webView:(WKWebView*)webView
    runJavaScriptTextInputPanelWithPrompt:(NSString*)prompt
                              defaultText:(NSString*)defaultText
                         initiatedByFrame:(WKFrameInfo*)frame
                        completionHandler:(void (^)(NSString* _Nullable result))
                                              completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:prompt];
  [alert addButtonWithTitle:@"OK"];
  [alert addButtonWithTitle:@"Cancel"];
  NSTextField* input =
      [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 300, 24)];
  [input setStringValue:defaultText ?: @""];
  [alert setAccessoryView:input];
  [alert.window setInitialFirstResponder:input];
  NSModalResponse response = [alert runModal];
  if (response == NSAlertFirstButtonReturn) {
    completionHandler([input stringValue]);
  } else {
    completionHandler(nil);
  }
}

// `<input type="file">`. WKWebView has no default handler; the host must
// present the open panel or the input stays inert. Honor multiple-selection and
// directory flags from the parameters, and attach as a sheet to the window.
- (void)webView:(WKWebView*)webView
    runOpenPanelWithParameters:(WKOpenPanelParameters*)parameters
              initiatedByFrame:(WKFrameInfo*)frame
             completionHandler:
                 (void (^)(NSArray<NSURL*>* _Nullable))completionHandler {
  NSOpenPanel* panel = [NSOpenPanel openPanel];
  [panel setAllowsMultipleSelection:parameters.allowsMultipleSelection];
  [panel setCanChooseDirectories:parameters.allowsDirectories];
  [panel setCanChooseFiles:!parameters.allowsDirectories];

  void (^handler)(NSModalResponse) = ^(NSModalResponse response) {
    if (response == NSModalResponseOK) {
      completionHandler([panel URLs]);
    } else {
      completionHandler(nil);
    }
  };

  NSWindow* window = webView.window;
  if (window) {
    [panel beginSheetModalForWindow:window completionHandler:handler];
  } else {
    handler([panel runModal]);
  }
}

@end

@interface LaufeyWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) WKWebViewBackend* backend;
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyWindowDelegate

- (BOOL)windowShouldClose:(NSWindow*)sender {
  return RuntimeLoader::GetInstance()->DispatchCloseRequestedEvent(
             self.windowId)
             ? YES
             : NO;
}

// Fires only for AppKit-driven closes (windowShouldClose: returned YES):
// without it the backend's per-window state — the NSWindow strong ref
// (releasedWhenClosed:NO), notification observers, and the "laufey" script
// message handler — would leak, and the window id would stay live (get_size
// still reporting the old frame, show() able to resurrect the window).
// CloseWindow() detaches the delegate before [window close], so the
// programmatic path can't double-clean through here.
- (void)windowWillClose:(NSNotification*)notification {
  if (self.backend) {
    self.backend->OnWindowClosedByUser(self.windowId);
  }
}

@end

// Mirrors the page's `document.title` onto the NSWindow title via KVO on
// WKWebView.title, matching the Windows (DocumentTitleChanged) and Linux
// (notify::title) backends — macOS was the only backend where a page setting
// `document.title` never reached the OS-level window title
// (denoland/deno#35711). An empty title (page without <title>) is ignored so
// it doesn't clobber the host-set default (app name).
@interface LaufeyTitleObserver : NSObject
@property(nonatomic, weak) NSWindow* window;
@end

@implementation LaufeyTitleObserver

- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
  if (![keyPath isEqualToString:@"title"]) {
    return;
  }
  NSString* title = change[NSKeyValueChangeNewKey];
  if ([title isKindOfClass:[NSString class]] && title.length > 0) {
    [self.window setTitle:title];
  }
}

@end

// Downloads. WKWebView only writes a download when the navigation is turned
// into one and the host picks a destination, so a page-triggered download (an
// `<a download>` click, a `Content-Disposition: attachment` response, a blob
// export) is inert without the delegate methods below. The save panel decides
// where the bytes go; dismissing it cancels the download. One delegate serves
// every download (the callbacks carry the WKDownload).

// File name to seed the panel with when the page (or the response) does not
// suggest one. Matches the Linux and Windows backends.
static NSString* const kDownloadFallbackName = @"download";

// True when the server asked for a save rather than a display. The engine can
// render many attachment types (text/plain, images), so `canShowMIMEType`
// alone would let `Content-Disposition: attachment` replace the page.
static BOOL LaufeyResponseIsAttachment(NSURLResponse* response) {
  if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
    return NO;
  }
  NSDictionary* headers = ((NSHTTPURLResponse*)response).allHeaderFields;
  for (NSString* field in headers) {
    if (![field isKindOfClass:[NSString class]] ||
        [field caseInsensitiveCompare:@"content-disposition"] !=
            NSOrderedSame) {
      continue;
    }
    id raw = headers[field];
    if (![raw isKindOfClass:[NSString class]]) {
      continue;
    }
    // Only the disposition type counts: `inline; filename="attachment.pdf"`
    // is not an attachment.
    NSString* disposition = raw;
    NSRange separator = [disposition rangeOfString:@";"];
    if (separator.location != NSNotFound) {
      disposition = [disposition substringToIndex:separator.location];
    }
    NSCharacterSet* whitespace =
        [NSCharacterSet whitespaceAndNewlineCharacterSet];
    disposition = [disposition stringByTrimmingCharactersInSet:whitespace];
    return [disposition caseInsensitiveCompare:@"attachment"] == NSOrderedSame;
  }
  return NO;
}

API_AVAILABLE(macos(11.3))
@interface LaufeyDownloadDelegate : NSObject <WKDownloadDelegate>
@end

@implementation LaufeyDownloadDelegate

// Hand the chosen URL to WebKit. NSSavePanel's "Replace" only asks: WKDownload
// fails instead of overwriting an existing file, so the old file has to go.
- (void)finishWithURL:(NSURL*)url
    completionHandler:(void (^)(NSURL* _Nullable))completionHandler {
  if (url) {
    NSFileManager* files = [NSFileManager defaultManager];
    BOOL isDirectory = NO;
    if ([files fileExistsAtPath:url.path isDirectory:&isDirectory] &&
        !isDirectory) {
      [files removeItemAtURL:url error:nil];
    }
  }
  completionHandler(url);
}

- (void)download:(WKDownload*)download
    decideDestinationUsingResponse:(NSURLResponse*)response
                 suggestedFilename:(NSString*)suggestedFilename
                 completionHandler:
                     (void (^)(NSURL* _Nullable))completionHandler {
  NSSavePanel* panel = [NSSavePanel savePanel];
  panel.nameFieldStringValue =
      suggestedFilename.length > 0 ? suggestedFilename : kDownloadFallbackName;

  NSWindow* window = download.webView.window;
  if (window) {
    [panel beginSheetModalForWindow:window
                  completionHandler:^(NSModalResponse panelResponse) {
                    NSURL* url =
                        panelResponse == NSModalResponseOK ? panel.URL : nil;
                    [self finishWithURL:url
                        completionHandler:completionHandler];
                  }];
  } else {
    NSModalResponse panelResponse = [panel runModal];
    NSURL* url = panelResponse == NSModalResponseOK ? panel.URL : nil;
    [self finishWithURL:url completionHandler:completionHandler];
  }
}

@end

// One delegate for the process: the callbacks carry the WKDownload, so there is
// no per-window state to keep, and a process-wide instance outlives a window
// closed while its download is still running.
API_AVAILABLE(macos(11.3))
static LaufeyDownloadDelegate* LaufeySharedDownloadDelegate(void) {
  static LaufeyDownloadDelegate* delegate =
      [[LaufeyDownloadDelegate alloc] init];
  return delegate;
}

@interface LaufeyNavigationDelegate : NSObject <WKNavigationDelegate>
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyNavigationDelegate

// Fired when a main-frame navigation finishes loading. Used to reveal a window
// created with LAUFEY_WINDOW_FLAG_HIDDEN once it has real content to show.
- (void)webView:(WKWebView*)webView
    didFinishNavigation:(WKNavigation*)navigation {
  RuntimeLoader::GetInstance()->DispatchPageLoadEvent(self.windowId);
}

// Downloads are opt-in: the navigation has to be turned into one here or the
// engine cancels it. `shouldPerformDownload` is set for `<a download>` clicks;
// a response the engine can't display, or one the server marked as an
// attachment, is the other entry point. Everything else keeps the default
// allow path untouched.
- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)navigationAction
                    decisionHandler:
                        (void (^)(WKNavigationActionPolicy))decisionHandler {
  WKNavigationActionPolicy policy = WKNavigationActionPolicyAllow;
  if (@available(macOS 11.3, *)) {
    if (navigationAction.shouldPerformDownload) {
      policy = WKNavigationActionPolicyDownload;
    }
  }
  decisionHandler(policy);
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationResponse:(WKNavigationResponse*)navigationResponse
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))
                                          decisionHandler {
  WKNavigationResponsePolicy policy = WKNavigationResponsePolicyAllow;
  if (@available(macOS 11.3, *)) {
    // Main-frame only: a subframe navigating to an attachment keeps the
    // existing (allow) behavior, as before.
    BOOL attachment = navigationResponse.isForMainFrame &&
                      LaufeyResponseIsAttachment(navigationResponse.response);
    if (!navigationResponse.canShowMIMEType || attachment) {
      policy = WKNavigationResponsePolicyDownload;
    }
  }
  decisionHandler(policy);
}

- (void)adoptDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  download.delegate = LaufeySharedDownloadDelegate();
}

- (void)webView:(WKWebView*)webView
     navigationAction:(WKNavigationAction*)navigationAction
    didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download];
}

- (void)webView:(WKWebView*)webView
    navigationResponse:(WKNavigationResponse*)navigationResponse
     didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download];
}

@end

namespace {

// NSEvent → W3C key/code lives in backend-common
// (laufey_common::NSEventKeyToKey / NSEventKeyToCode). Local aliases keep the
// existing callers compiling.
inline std::string NSEventKeyToString(NSEvent* event) {
  return laufey_common::NSEventKeyToKey((__bridge void*)event);
}
inline std::string NSEventKeyCodeToCode(unsigned short keyCode) {
  return laufey_common::NSEventKeyToCode(keyCode);
}

uint32_t NSModifierFlagsToLaufey(NSEventModifierFlags flags) {
  uint32_t modifiers = 0;
  if (flags & NSEventModifierFlagShift)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (flags & NSEventModifierFlagControl)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (flags & NSEventModifierFlagOption)
    modifiers |= LAUFEY_MOD_ALT;
  if (flags & NSEventModifierFlagCommand)
    modifiers |= LAUFEY_MOD_META;
  return modifiers;
}

int NSButtonToLaufey(NSInteger buttonNumber) {
  switch (buttonNumber) {
    case 0:
      return LAUFEY_MOUSE_BUTTON_LEFT;
    case 1:
      return LAUFEY_MOUSE_BUTTON_RIGHT;
    case 2:
      return LAUFEY_MOUSE_BUTTON_MIDDLE;
    case 3:
      return LAUFEY_MOUSE_BUTTON_BACK;
    case 4:
      return LAUFEY_MOUSE_BUTTON_FORWARD;
    default:
      return LAUFEY_MOUSE_BUTTON_LEFT;
  }
}

}  // namespace

// --- WKWebViewBackend implementation ---

WKWebViewBackend::WKWebViewBackend() {}

WKWebViewBackend::~WKWebViewBackend() {
  RemoveGlobalMonitors();
  // Close all remaining windows
  std::lock_guard<std::mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    @autoreleasepool {
      if (state.focus_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.focus_observer];
      if (state.blur_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.blur_observer];
      if (state.resize_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.resize_observer];
      if (state.move_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.move_observer];
      if (state.webview)
        [state.webview.configuration.userContentController
            removeScriptMessageHandlerForName:@"laufey"];
      // Detach the delegate: AppKit may keep an on-screen window alive past
      // this destructor, and its windowWillClose: would otherwise call back
      // into this destroyed backend.
      if (state.window)
        [state.window setDelegate:nil];
      UnregisterNSWindow(state.window);
    }
  }
  windows_.clear();
}

MacWindowState* WKWebViewBackend::GetWindow(uint32_t window_id) {
  auto it = windows_.find(window_id);
  return it != windows_.end() ? &it->second : nullptr;
}

void WKWebViewBackend::RemoveWindowState(uint32_t window_id) {
  auto it = windows_.find(window_id);
  if (it == windows_.end())
    return;

  auto& state = it->second;
  @autoreleasepool {
    if (state.focus_observer)
      [[NSNotificationCenter defaultCenter]
          removeObserver:state.focus_observer];
    if (state.blur_observer)
      [[NSNotificationCenter defaultCenter] removeObserver:state.blur_observer];
    if (state.resize_observer)
      [[NSNotificationCenter defaultCenter]
          removeObserver:state.resize_observer];
    if (state.move_observer)
      [[NSNotificationCenter defaultCenter] removeObserver:state.move_observer];
    if (state.webview && state.title_observer)
      [state.webview removeObserver:state.title_observer forKeyPath:@"title"];
    if (state.webview)
      [state.webview.configuration.userContentController
          removeScriptMessageHandlerForName:@"laufey"];
    if (state.window)
      [state.window setDelegate:nil];
    UnregisterNSWindow(state.window);
  }
  windows_.erase(it);
}

void WKWebViewBackend::OnWindowClosedByUser(uint32_t window_id) {
  // Main thread (AppKit delivers windowWillClose: there); safe to take the
  // lock and tear down state while the window finishes closing.
  std::lock_guard<std::mutex> lock(windows_mutex_);
  RemoveWindowState(window_id);
}

void WKWebViewBackend::InstallGlobalMonitors() {
  if (monitors_installed_)
    return;
  monitors_installed_ = true;

  keyboard_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskKeyDown |
                                            NSEventMaskKeyUp)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;

                                     int state =
                                         ([event type] == NSEventTypeKeyDown)
                                             ? LAUFEY_KEY_PRESSED
                                             : LAUFEY_KEY_RELEASED;
                                     std::string key =
                                         NSEventKeyToString(event);
                                     std::string code =
                                         NSEventKeyCodeToCode([event keyCode]);
                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     bool repeat = [event isARepeat];

                                     RuntimeLoader::GetInstance()
                                         ->DispatchKeyboardEvent(
                                             wid, state, key.c_str(),
                                             code.c_str(), modifiers, repeat);

                                     return event;
                                   }];

  mouse_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown |
                                            NSEventMaskLeftMouseUp |
                                            NSEventMaskRightMouseDown |
                                            NSEventMaskRightMouseUp |
                                            NSEventMaskOtherMouseDown |
                                            NSEventMaskOtherMouseUp)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;

                                     int state;
                                     switch ([event type]) {
                                       case NSEventTypeLeftMouseDown:
                                       case NSEventTypeRightMouseDown:
                                       case NSEventTypeOtherMouseDown:
                                         state = LAUFEY_MOUSE_PRESSED;
                                         break;
                                       default:
                                         state = LAUFEY_MOUSE_RELEASED;
                                         break;
                                     }

                                     int button =
                                         NSButtonToLaufey([event buttonNumber]);
                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     int32_t click_count =
                                         (int32_t)[event clickCount];

                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchMouseClickEvent(
                                             wid, state, button, x, y,
                                             modifiers, click_count);

                                     return event;
                                   }];

  mouse_move_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved |
                                            NSEventMaskLeftMouseDragged |
                                            NSEventMaskRightMouseDragged |
                                            NSEventMaskOtherMouseDragged)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;

                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchMouseMoveEvent(wid, x, y,
                                                                  modifiers);
                                     return event;
                                   }];

  scroll_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;

                                     double delta_x = [event scrollingDeltaX];
                                     double delta_y = [event scrollingDeltaY];
                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);

                                     int32_t delta_mode =
                                         [event hasPreciseScrollingDeltas]
                                             ? LAUFEY_WHEEL_DELTA_PIXEL
                                             : LAUFEY_WHEEL_DELTA_LINE;

                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchWheelEvent(
                                             wid, delta_x, delta_y, x, y,
                                             modifiers, delta_mode);
                                     return event;
                                   }];
}

void WKWebViewBackend::RemoveGlobalMonitors() {
  @autoreleasepool {
    if (keyboard_monitor_) {
      [NSEvent removeMonitor:keyboard_monitor_];
      keyboard_monitor_ = nil;
    }
    if (mouse_monitor_) {
      [NSEvent removeMonitor:mouse_monitor_];
      mouse_monitor_ = nil;
    }
    if (mouse_move_monitor_) {
      [NSEvent removeMonitor:mouse_move_monitor_];
      mouse_move_monitor_ = nil;
    }
    if (scroll_monitor_) {
      [NSEvent removeMonitor:scroll_monitor_];
      scroll_monitor_ = nil;
    }
    if (forward_mouse_monitor_) {
      [NSEvent removeMonitor:forward_mouse_monitor_];
      forward_mouse_monitor_ = nil;
    }
    if (forward_mouse_move_monitor_) {
      [NSEvent removeMonitor:forward_mouse_move_monitor_];
      forward_mouse_move_monitor_ = nil;
    }
    if (forward_scroll_monitor_) {
      [NSEvent removeMonitor:forward_scroll_monitor_];
      forward_scroll_monitor_ = nil;
    }
  }
}

void WKWebViewBackend::CreateWindow(uint32_t window_id, int width, int height) {
  CreateWindowEx(window_id, width, height, 0);
}

void WKWebViewBackend::CreateWindowEx(uint32_t window_id, int width, int height,
                                      uint32_t flags) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      InstallGlobalMonitors();

      bool frameless = (flags & LAUFEY_WINDOW_FLAG_FRAMELESS) != 0;
      bool no_activate = (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0;
      bool transparent = (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT) != 0;
      // Ignored on a frameless window, which has no title bar to begin with.
      bool transparent_titlebar =
          !frameless && (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR) != 0;

      NSRect frame = NSMakeRect(0, 0, width, height);
      NSWindowStyleMask style = NSWindowStyleMaskClosable |
                                NSWindowStyleMaskMiniaturizable |
                                NSWindowStyleMaskResizable;
      if (frameless) {
        // Drop the title bar and standard chrome; borderless content area.
        style = NSWindowStyleMaskBorderless | NSWindowStyleMaskResizable;
      } else {
        style |= NSWindowStyleMaskTitled;
      }
      if (transparent_titlebar) {
        // Let the content view extend the full height of the window, up under
        // the title bar (made transparent below).
        style |= NSWindowStyleMaskFullSizeContentView;
      }

      NSWindow* window;
      if (no_activate) {
        // A real non-activating NSPanel floats above normal windows and can
        // take key focus without activating the app — the native menu-bar /
        // tray popover behavior.
        style |= NSWindowStyleMaskNonactivatingPanel;
        NSPanel* panel =
            [[NSPanel alloc] initWithContentRect:frame
                                       styleMask:style
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
        [panel setBecomesKeyOnlyIfNeeded:YES];
        [panel setFloatingPanel:YES];
        [panel setHidesOnDeactivate:NO];
        [panel setLevel:NSPopUpMenuWindowLevel];
        [panel
            setCollectionBehavior:NSWindowCollectionBehaviorCanJoinAllSpaces |
                                  NSWindowCollectionBehaviorTransient |
                                  NSWindowCollectionBehaviorIgnoresCycle];
        window = panel;
      } else if (frameless) {
        // Borderless windows must be told they can become key/main, otherwise
        // they receive no keyboard or mouse input (see LaufeyKeyableWindow).
        window = [[LaufeyKeyableWindow alloc]
            initWithContentRect:frame
                      styleMask:style
                        backing:NSBackingStoreBuffered
                          defer:NO];
      } else {
        window = [[NSWindow alloc] initWithContentRect:frame
                                             styleMask:style
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
      }
      // Under ARC this object's lifetime is owned entirely by our strong
      // references (the windows_ map, the local `win` in CloseWindow, and the
      // event-monitor / notification blocks that capture it). AppKit's legacy
      // default is releasedWhenClosed == YES, which makes `[window close]`
      // perform an *extra* release that ARC never balances. That over-release
      // deallocates the window while it is still referenced, and the stale
      // pointer is drained on the next main-thread autorelease-pool cleanup —
      // an EXC_BAD_ACCESS (freed 0xa1a1a1a1 pattern) seconds after the window
      // closes. Opt out so ARC is the sole owner of the window's lifetime.
      [window setReleasedWhenClosed:NO];

      if (transparent_titlebar) {
        // Hidden/inset title bar (Electron `titleBarStyle: 'hidden'`): the web
        // content fills the whole window, including the strip behind the title
        // bar, which is made transparent with its text hidden so the standard
        // traffic-light buttons float over the page. The app insets its own UI
        // to clear the buttons. Mirrors the CEF backend's transparent-titlebar
        // path (ConfigureNSWindowTransparentTitlebarForCefHandle).
        window.titlebarAppearsTransparent = YES;
        window.titleVisibility = NSWindowTitleHidden;
      }

      [window center];

      LaufeyWindowDelegate* delegate = [[LaufeyWindowDelegate alloc] init];
      delegate.backend = this;
      delegate.windowId = window_id;
      [window setDelegate:delegate];

      LaufeyScriptMessageHandler* handler =
          [[LaufeyScriptMessageHandler alloc] init];
      handler.backend = this;
      handler.windowId = window_id;

      WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
      [config.userContentController addScriptMessageHandler:handler
                                                       name:@"laufey"];

      // Install the in-process app:// scheme handler (must be set on the
      // configuration before the WKWebView is created). Requests are bridged
      // into the runtime's memory transport; if no runtime handler is
      // registered the exchange is finished immediately.
      LaufeyURLSchemeHandler* schemeHandler =
          [[LaufeyURLSchemeHandler alloc] init];
      schemeHandler.windowId = window_id;
      [config setURLSchemeHandler:schemeHandler
                     forURLScheme:@(LAUFEY_APP_SCHEME)];

      std::string initScript =
          BuildInitScript(RuntimeLoader::GetInstance()->GetJsNamespace(),
                          "window.webkit.messageHandlers.laufey.postMessage({\n"
                          "            callId: callId,\n"
                          "            method: path.join('.'),\n"
                          "            args: processedArgs\n"
                          "          });");
      WKUserScript* script = [[WKUserScript alloc]
            initWithSource:[NSString stringWithUTF8String:initScript.c_str()]
             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
          forMainFrameOnly:YES];
      [config.userContentController addUserScript:script];

      WKWebView* webview = [[WKWebView alloc] initWithFrame:frame
                                              configuration:config];
      if ([webview respondsToSelector:@selector(setInspectable:)]) {
        [webview setInspectable:YES];
      }
      LaufeyUIDelegate* uiDelegate = [[LaufeyUIDelegate alloc] init];
      webview.UIDelegate = uiDelegate;
      LaufeyNavigationDelegate* navDelegate =
          [[LaufeyNavigationDelegate alloc] init];
      navDelegate.windowId = window_id;
      webview.navigationDelegate = navDelegate;

      if (transparent) {
        // Make the window non-opaque with a clear backdrop and stop the
        // WKWebView from painting its own opaque background, so any region the
        // page leaves transparent shows whatever is behind the window.
        [window setOpaque:NO];
        [window setBackgroundColor:[NSColor clearColor]];
        // `drawsBackground` is an undocumented but long-stable WKWebView
        // property; KVC keeps us off the private @interface.
        @try {
          [webview setValue:@NO forKey:@"drawsBackground"];
        } @catch (NSException*) {
          // Older/newer WebKit without the key: fall back to a clear layer.
        }
      }

      [window setContentView:webview];
      // Route input into the web content once the window becomes key.
      [window makeFirstResponder:webview];

      RegisterNSWindow(window, window_id);

      // Per-window notification observers
      id focus_obs = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowDidBecomeKeyNotification
                      object:window
                       queue:nil
                  usingBlock:^(NSNotification*) {
                    RuntimeLoader::GetInstance()->DispatchFocusedEvent(
                        window_id, 1);
                    // Swap to this window's menu
                    std::lock_guard<std::mutex> lock(windows_mutex_);
                    auto* state = GetWindow(window_id);
                    if (state && state->menu) {
                      [NSApp setMainMenu:state->menu];
                    }
                  }];

      id blur_obs = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowDidResignKeyNotification
                      object:window
                       queue:nil
                  usingBlock:^(NSNotification*) {
                    RuntimeLoader::GetInstance()->DispatchFocusedEvent(
                        window_id, 0);
                  }];

      id resize_obs = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowDidResizeNotification
                      object:window
                       queue:nil
                  usingBlock:^(NSNotification* note) {
                    NSWindow* w = [note object];
                    if (w) {
                      NSRect f = [[w contentView] frame];
                      RuntimeLoader::GetInstance()->DispatchResizeEvent(
                          window_id, (int)f.size.width, (int)f.size.height);
                    }
                  }];

      id move_obs = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowDidMoveNotification
                      object:window
                       queue:nil
                  usingBlock:^(NSNotification* note) {
                    NSWindow* w = [note object];
                    if (w) {
                      // Report top-left global coordinates, matching the
                      // convention SetWindowPosition/GetWindowPosition use —
                      // the raw Cocoa bottom-left origin previously leaked
                      // through here (denoland/deno#36119).
                      NSRect f = [w frame];
                      NSScreen* primary = [[NSScreen screens] firstObject];
                      CGFloat screenH = primary ? primary.frame.size.height : 0;
                      RuntimeLoader::GetInstance()->DispatchMoveEvent(
                          window_id, (int)f.origin.x,
                          (int)(screenH - f.origin.y - f.size.height));
                    }
                  }];

      LaufeyTitleObserver* titleObserver = [[LaufeyTitleObserver alloc] init];
      titleObserver.window = window;
      [webview addObserver:titleObserver
                forKeyPath:@"title"
                   options:NSKeyValueObservingOptionNew
                   context:nil];

      MacWindowState state;
      state.window_id = window_id;
      state.window = window;
      state.webview = webview;
      state.message_handler = handler;
      state.window_delegate = delegate;
      state.ui_delegate = uiDelegate;
      state.navigation_delegate = navDelegate;
      state.focus_observer = focus_obs;
      state.blur_observer = blur_obs;
      state.resize_observer = resize_obs;
      state.move_observer = move_obs;
      state.title_observer = titleObserver;

      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        windows_[window_id] = state;
      }

      bool hidden = (flags & LAUFEY_WINDOW_FLAG_HIDDEN) != 0;
      if (hidden) {
        // Leave the window unmapped; the embedder reveals it later (typically
        // from a page-load handler) so the empty initial frame is never shown.
      } else if (no_activate) {
        // Show without activating the app / stealing focus.
        [window orderFrontRegardless];
      } else {
        [window makeKeyAndOrderFront:nil];
      }
    }
  });
}

void WKWebViewBackend::CloseWindow(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto it = windows_.find(window_id);
        if (it == windows_.end())
          return;
        win = it->second.window;
        RemoveWindowState(window_id);
      }
      if (!win)
        return;
      [win close];
    }
  });
}

void WKWebViewBackend::OpenExternalURL(const std::string& url) {
  std::string urlCopy = url;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSURL* nsurl =
          [NSURL URLWithString:[NSString stringWithUTF8String:urlCopy.c_str()]];
      if (nsurl) {
        [[NSWorkspace sharedWorkspace] openURL:nsurl];
      }
    }
  });
}

void WKWebViewBackend::Navigate(uint32_t window_id, const std::string& url) {
  std::string urlCopy = url;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;

      if (urlCopy.find("data:text/html,") == 0) {
        NSString* html = [NSString stringWithUTF8String:urlCopy.c_str() + 15];
        html = [html stringByRemovingPercentEncoding];
        [state->webview loadHTMLString:html baseURL:nil];
        return;
      }

      NSURL* nsurl =
          [NSURL URLWithString:[NSString stringWithUTF8String:urlCopy.c_str()]];
      if (nsurl && nsurl.scheme && nsurl.scheme.length > 0) {
        NSURLRequest* request = [NSURLRequest requestWithURL:nsurl];
        [state->webview loadRequest:request];
      } else {
        NSString* path = [NSString stringWithUTF8String:urlCopy.c_str()];
        NSURL* fileURL = [NSURL fileURLWithPath:path];
        if (fileURL) {
          [state->webview loadFileURL:fileURL allowingReadAccessToURL:fileURL];
        }
      }
    }
  });
}

void WKWebViewBackend::SetTitle(uint32_t window_id, const std::string& title) {
  std::string titleCopy = title;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        [state->window
            setTitle:[NSString stringWithUTF8String:titleCopy.c_str()]];
      }
    }
  });
}

void WKWebViewBackend::ExecuteJs(uint32_t window_id, const std::string& script,
                                 laufey_js_result_fn callback,
                                 void* callback_data) {
  std::string scriptCopy = script;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state) {
        if (callback)
          callback(nullptr, nullptr, callback_data);
        return;
      }
      if (!callback) {
        [state->webview
            evaluateJavaScript:[NSString
                                   stringWithUTF8String:scriptCopy.c_str()]
             completionHandler:nil];
        return;
      }
      [state->webview
          evaluateJavaScript:[NSString stringWithUTF8String:scriptCopy.c_str()]
           completionHandler:^(id result, NSError* error) {
             if (error) {
               std::string errMsg = [[error localizedDescription] UTF8String];
               auto errVal = laufey::Value::String(errMsg);
               laufey_value errLaufey(errVal);
               callback(nullptr, &errLaufey, callback_data);
               return;
             }
             if (!result || [result isKindOfClass:[NSNull class]]) {
               callback(nullptr, nullptr, callback_data);
               return;
             }
             // Convert the result to JSON, then parse it back into a
             // laufey::Value
             NSError* jsonError = nil;
             NSData* jsonData = nil;
             if ([NSJSONSerialization isValidJSONObject:@[ result ]]) {
               // Wrap in array to handle primitives
               jsonData = [NSJSONSerialization dataWithJSONObject:@[ result ]
                                                          options:0
                                                            error:&jsonError];
             }
             if (jsonData) {
               NSString* jsonStr =
                   [[NSString alloc] initWithData:jsonData
                                         encoding:NSUTF8StringEncoding];
               // Parse the wrapped array, extract first element
               auto parsed = json::ParseJson([jsonStr UTF8String]);
               if (parsed && parsed->IsList() && !parsed->GetList().empty()) {
                 laufey_value resultLaufey(parsed->GetList()[0]);
                 callback(&resultLaufey, nullptr, callback_data);
               } else {
                 callback(nullptr, nullptr, callback_data);
               }
             } else if ([result isKindOfClass:[NSNumber class]]) {
               // Handle numbers that aren't valid JSON objects on their own
               NSNumber* num = (NSNumber*)result;
               const char* objcType = [num objCType];
               if (strcmp(objcType, @encode(BOOL)) == 0 ||
                   strcmp(objcType, @encode(char)) == 0) {
                 auto val = laufey::Value::Bool([num boolValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               } else if (strcmp(objcType, @encode(int)) == 0 ||
                          strcmp(objcType, @encode(long)) == 0 ||
                          strcmp(objcType, @encode(long long)) == 0) {
                 auto val = laufey::Value::Int([num intValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               } else {
                 auto val = laufey::Value::Double([num doubleValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               }
             } else if ([result isKindOfClass:[NSString class]]) {
               auto val = laufey::Value::String([(NSString*)result UTF8String]);
               laufey_value laufey(val);
               callback(&laufey, nullptr, callback_data);
             } else {
               callback(nullptr, nullptr, callback_data);
             }
           }];
    }
  });
}

void WKWebViewBackend::PrintToPdf(uint32_t window_id,
                                  laufey_pdf_result_fn callback,
                                  void* callback_data) {
  if (!callback)
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      // Scope the lock to the lookup only: the callback is an arbitrary user
      // FnOnce that may re-enter backend APIs taking this same non-recursive
      // mutex on this thread. Using the webview after unlock is safe because
      // window teardown also runs on this (main) thread.
      WKWebView* webview = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state)
          webview = state->webview;
      }
      if (!webview) {
        callback(nullptr, 0, "window not found", callback_data);
        return;
      }
      if (@available(macOS 11.0, *)) {
        WKPDFConfiguration* config = [[WKPDFConfiguration alloc] init];
        [webview
            createPDFWithConfiguration:config
                     completionHandler:^(NSData* pdfData, NSError* error) {
                       if (error || !pdfData) {
                         std::string msg =
                             error ? [[error localizedDescription] UTF8String]
                                   : "failed to create PDF";
                         callback(nullptr, 0, msg.c_str(), callback_data);
                         return;
                       }
                       const uint8_t* bytes =
                           static_cast<const uint8_t*>([pdfData bytes]);
                       size_t len = [pdfData length];
                       callback(len ? bytes : nullptr, len, nullptr,
                                callback_data);
                     }];
      } else {
        callback(nullptr, 0, "print_to_pdf requires macOS 11 or newer",
                 callback_data);
      }
    }
  });
}

void WKWebViewBackend::Quit() {
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp stop:nil];
    NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSMakePoint(0, 0)
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    [NSApp postEvent:event atStart:YES];
  });
}

// AppKit's global coordinate space is bottom-left-anchored to the *primary*
// screen ([[NSScreen screens] firstObject], the one with the menu bar), while
// the laufey API speaks top-left global coordinates. Converting against the
// window's *current* screen — its local height, ignoring its global origin
// offset — lands windows in the wrong place on any multi-display setup
// (denoland/deno#36119). Always convert against the primary screen.
static CGFloat PrimaryScreenHeight() {
  NSScreen* primary = [[NSScreen screens] firstObject];
  return primary ? primary.frame.size.height : 0;
}

void WKWebViewBackend::SetWindowSize(uint32_t window_id, int width,
                                     int height) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        // Content size, matching CreateWindow's initWithContentRect: —
        // setting the *frame* size here made setSize(w, h) produce a window
        // whose page area was smaller than an identically-sized CreateWindow
        // by the title-bar height (denoland/deno#36119).
        [state->window setContentSize:NSMakeSize(width, height)];
      }
    }
  });
}

void WKWebViewBackend::GetWindowSize(uint32_t window_id, int* width,
                                     int* height) {
  __block int w = 0, h = 0;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      // Content size, for symmetry with CreateWindow / SetWindowSize and the
      // resize event.
      NSRect content =
          [state->window contentRectForFrameRect:[state->window frame]];
      w = static_cast<int>(content.size.width);
      h = static_cast<int>(content.size.height);
    }
  });
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void WKWebViewBackend::SetWindowPosition(uint32_t window_id, int x, int y) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        NSRect frame = [state->window frame];
        CGFloat flippedY = PrimaryScreenHeight() - y - frame.size.height;
        [state->window setFrameOrigin:NSMakePoint(x, flippedY)];
      }
    }
  });
}

void WKWebViewBackend::GetWindowPosition(uint32_t window_id, int* x, int* y) {
  __block int px = 0, py = 0;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      NSRect frame = [state->window frame];
      px = static_cast<int>(frame.origin.x);
      py = static_cast<int>(PrimaryScreenHeight() - frame.origin.y -
                            frame.size.height);
    }
  });
  if (x)
    *x = px;
  if (y)
    *y = py;
}

void WKWebViewBackend::SetResizable(uint32_t window_id, bool resizable) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        NSWindowStyleMask mask = [state->window styleMask];
        if (resizable) {
          mask |= NSWindowStyleMaskResizable;
        } else {
          mask &= ~NSWindowStyleMaskResizable;
        }
        [state->window setStyleMask:mask];
      }
    }
  });
}

bool WKWebViewBackend::IsResizable(uint32_t window_id) {
  __block bool result = false;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = ([state->window styleMask] & NSWindowStyleMaskResizable) != 0;
    }
  });
  return result;
}

void WKWebViewBackend::SetAlwaysOnTop(uint32_t window_id, bool always_on_top) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        [state->window setLevel:always_on_top ? NSFloatingWindowLevel
                                              : NSNormalWindowLevel];
      }
    }
  });
}

bool WKWebViewBackend::IsAlwaysOnTop(uint32_t window_id) {
  __block bool result = false;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = [state->window level] >= NSFloatingWindowLevel;
    }
  });
  return result;
}

void WKWebViewBackend::SetWindowOpacity(uint32_t window_id, double opacity) {
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        [state->window setAlphaValue:(CGFloat)opacity];
      }
    }
  });
}

double WKWebViewBackend::GetWindowOpacity(uint32_t window_id) {
  __block double result = 1.0;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = (double)[state->window alphaValue];
    }
  });
  return result;
}

void WKWebViewBackend::SetClickPassthrough(uint32_t window_id, bool enabled) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        [state->window setIgnoresMouseEvents:enabled];
      }
    }
  });
}

bool WKWebViewBackend::IsClickPassthrough(uint32_t window_id) {
  __block bool result = false;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = [state->window ignoresMouseEvents];
    }
  });
  return result;
}

void WKWebViewBackend::SetClickPassthroughForward(uint32_t window_id,
                                                  bool forward) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (!state)
          return;
        state->click_passthrough_forward = forward;
      }
      UpdateForwardMonitors();
    }
  });
}

bool WKWebViewBackend::IsClickPassthroughForward(uint32_t window_id) {
  __block bool result = false;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = state->click_passthrough_forward;
    }
  });
  return result;
}

uint32_t WKWebViewBackend::ForwardTargetAt(NSPoint screen_point,
                                           NSWindow** out_win) {
  std::lock_guard<std::mutex> lock(windows_mutex_);
  // orderedWindows is front-to-back, so overlapping forwarding windows
  // resolve to the one visually on top.
  for (NSWindow* win in [NSApp orderedWindows]) {
    uint32_t wid = LaufeyIdForNSWindow(win);
    if (wid == 0)
      continue;
    auto it = windows_.find(wid);
    if (it == windows_.end())
      continue;
    // Forwarding only reports events the OS routed elsewhere *because of
    // passthrough*; without ignoresMouseEvents an event over this frame that
    // reached another app was simply over an occluding window.
    if (!it->second.click_passthrough_forward || ![win ignoresMouseEvents] ||
        ![win isVisible])
      continue;
    if (!NSPointInRect(screen_point, [win frame]))
      continue;
    if (out_win)
      *out_win = win;
    return wid;
  }
  return 0;
}

void WKWebViewBackend::UpdateForwardMonitors() {
  bool any_forwarding = false;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    for (auto& [id, state] : windows_) {
      if (state.click_passthrough_forward) {
        any_forwarding = true;
        break;
      }
    }
  }

  if (!any_forwarding) {
    if (forward_mouse_monitor_) {
      [NSEvent removeMonitor:forward_mouse_monitor_];
      forward_mouse_monitor_ = nil;
    }
    if (forward_mouse_move_monitor_) {
      [NSEvent removeMonitor:forward_mouse_move_monitor_];
      forward_mouse_move_monitor_ = nil;
    }
    if (forward_scroll_monitor_) {
      [NSEvent removeMonitor:forward_scroll_monitor_];
      forward_scroll_monitor_ = nil;
    }
    return;
  }
  if (forward_mouse_monitor_)
    return;

  // Global monitors observe events delivered to OTHER applications — exactly
  // what a passthrough window's events become. (They never fire for events
  // this app receives itself, so there is no double dispatch with the local
  // monitors above.) A global monitor event carries no NSWindow, so
  // locationInWindow is already in screen coordinates.
  forward_mouse_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown |
                                             NSEventMaskLeftMouseUp |
                                             NSEventMaskRightMouseDown |
                                             NSEventMaskRightMouseUp |
                                             NSEventMaskOtherMouseDown |
                                             NSEventMaskOtherMouseUp)
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      int state;
                                      switch ([event type]) {
                                        case NSEventTypeLeftMouseDown:
                                        case NSEventTypeRightMouseDown:
                                        case NSEventTypeOtherMouseDown:
                                          state = LAUFEY_MOUSE_PRESSED;
                                          break;
                                        default:
                                          state = LAUFEY_MOUSE_RELEASED;
                                          break;
                                      }
                                      int button = NSButtonToLaufey(
                                          [event buttonNumber]);
                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      int32_t click_count =
                                          (int32_t)[event clickCount];

                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchMouseClickEvent(
                                              wid, state, button, x, y,
                                              modifiers, click_count);
                                    }];

  forward_mouse_move_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved |
                                             NSEventMaskLeftMouseDragged |
                                             NSEventMaskRightMouseDragged |
                                             NSEventMaskOtherMouseDragged)
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchMouseMoveEvent(wid, x, y,
                                                                   modifiers);
                                    }];

  forward_scroll_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      double delta_x = [event scrollingDeltaX];
                                      double delta_y = [event scrollingDeltaY];
                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      int32_t delta_mode =
                                          [event hasPreciseScrollingDeltas]
                                              ? LAUFEY_WHEEL_DELTA_PIXEL
                                              : LAUFEY_WHEEL_DELTA_LINE;

                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchWheelEvent(
                                              wid, delta_x, delta_y, x, y,
                                              modifiers, delta_mode);
                                    }];
}

bool WKWebViewBackend::IsVisible(uint32_t window_id) {
  __block bool result = false;
  dispatch_sync(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = [state->window isVisible];
    }
  });
  return result;
}

void WKWebViewBackend::Show(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      WKWebView* web = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          web = state->webview;
        }
      }
      if (!win)
        return;
      [win makeKeyAndOrderFront:nil];
      if (web)
        [win makeFirstResponder:web];
    }
  });
}

void WKWebViewBackend::Hide(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
        }
      }
      if (!win)
        return;
      [win orderOut:nil];
    }
  });
}

void WKWebViewBackend::Focus(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      WKWebView* web = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          web = state->webview;
        }
      }
      if (win) {
        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        if (web)
          [win makeFirstResponder:web];
      }
    }
  });
}

void WKWebViewBackend::PostUiTask(void (*task)(void*), void* data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    task(data);
  });
}

void WKWebViewBackend::InvokeJsCallback(uint32_t window_id,
                                        uint64_t callback_id,
                                        laufey::ValuePtr args) {
  std::string argsJson = json::Serialize(args);
  std::string script = BuildInvokeCallbackScript(callback_id, argsJson);
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      // window_id == 0 means broadcast to all windows
      if (window_id == 0) {
        for (auto& [wid, state] : windows_) {
          [state.webview evaluateJavaScript:js completionHandler:nil];
        }
      } else {
        auto* state = GetWindow(window_id);
        if (state) {
          [state->webview evaluateJavaScript:js completionHandler:nil];
        }
      }
    }
  });
}

void WKWebViewBackend::ReleaseJsCallback(uint32_t window_id,
                                         uint64_t callback_id) {
  std::string script = BuildReleaseCallbackScript(callback_id);
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      if (window_id == 0) {
        for (auto& [wid, state] : windows_) {
          [state.webview evaluateJavaScript:js completionHandler:nil];
        }
      } else {
        auto* state = GetWindow(window_id);
        if (state) {
          [state->webview evaluateJavaScript:js completionHandler:nil];
        }
      }
    }
  });
}

void WKWebViewBackend::RespondToJsCall(uint32_t window_id, uint64_t call_id,
                                       laufey::ValuePtr result,
                                       laufey::ValuePtr error) {
  std::string resultJson = json::Serialize(result);
  std::string errorJson = error ? json::Serialize(error) : "null";
  std::string script = BuildRespondScript(call_id, resultJson, errorJson,
                                          static_cast<bool>(error));
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      [state->webview evaluateJavaScript:js completionHandler:nil];
    }
  });
}

void WKWebViewBackend::Run() {
  @autoreleasepool {
    [NSApp run];
  }
}

void WKWebViewBackend::HandleJsMessage(uint32_t window_id, uint64_t call_id,
                                       const std::string& method,
                                       laufey::ValuePtr args) {
  RuntimeLoader::GetInstance()->OnJsCall(window_id, call_id, method, args);
}

// --- Application Menu / Context Menu ---
//
// Menu construction lives in backend-common
// (laufey_common::BuildNSMenuFromValue).

void WKWebViewBackend::SetApplicationMenu(uint32_t window_id,
                                          laufey_value_t* menu_template,
                                          const laufey_backend_api_t* api,
                                          laufey_menu_click_fn on_click,
                                          void* on_click_data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    NSMenu* menubar = laufey_common::BuildNSMenuFromValue(
        menu_template, api, on_click, on_click_data, window_id);
    if (menubar) {
      EnsureEditMenu(menubar);
      // Store the menu for this window
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          state->menu = menubar;
        }
      }
      // If this window is currently the key window, apply immediately
      NSWindow* keyWin = [NSApp keyWindow];
      uint32_t keyWid = LaufeyIdForNSWindow(keyWin);
      if (keyWid == window_id) {
        [NSApp setMainMenu:menubar];
      }
    }
  });
}

void WKWebViewBackend::ShowContextMenu(uint32_t window_id, int x, int y,
                                       laufey_value_t* menu_template,
                                       const laufey_backend_api_t* api,
                                       laufey_menu_click_fn on_click,
                                       void* on_click_data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    NSMenu* menu = laufey_common::BuildNSMenuFromValue(
        menu_template, api, on_click, on_click_data, window_id);
    if (!menu)
      return;

    NSWindow* win = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        win = state->window;
    }
    if (!win)
      return;

    NSView* view = [win contentView];
    // LAUFEY coordinates are window-relative with a top-left origin (the web
    // convention). -popUpMenuPositioningItem:atLocation:inView: reads the
    // location in the view's *own* coordinate system, which is top-left only
    // when the view is flipped. The content view here is the WKWebView, and
    // -[WKWebView isFlipped] is YES, so flipping unconditionally put the menu
    // at (height - y) — mirrored about the window's midline. Only convert for
    // views that really are bottom-left.
    NSPoint loc =
        NSMakePoint(x, [view isFlipped] ? y : [view frame].size.height - y);
    [menu popUpMenuPositioningItem:nil atLocation:loc inView:view];
  });
}

void WKWebViewBackend::OpenDevTools(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->webview) {
      // WKWebView._inspector.show is available on macOS 13.3+
      @try {
        id inspector = [state->webview valueForKey:@"_inspector"];
        if (inspector) {
          [inspector performSelector:@selector(show)];
        }
      } @catch (NSException*) {
        // Fallback: not available on this macOS version
      }
    }
  });
}

int WKWebViewBackend::ShowDialog(uint32_t /*window_id*/, int dialog_type,
                                 const std::string& title,
                                 const std::string& message,
                                 const std::string& default_value,
                                 char** out_input_value) {
  return laufey_common::ShowDialogMac(dialog_type, title, message,
                                      default_value, out_input_value);
}

// --- Dock (macOS) ---
//
// Dock menu + reopen handler storage lives in backend-common; the
// AppDelegate in main_mac.mm reads via laufey_common::{Get,Set,Fire}*.

void WKWebViewBackend::SetDockBadge(const char* badge_or_null) {
  laufey_common::SetDockBadgeMac(badge_or_null);
}

void WKWebViewBackend::BounceDock(int type) {
  laufey_common::BounceDockMac(type);
}

void WKWebViewBackend::SetDockMenu(laufey_value_t* menu_template,
                                   const laufey_backend_api_t* api,
                                   laufey_menu_click_fn on_click,
                                   void* on_click_data) {
  if (!menu_template) {
    dispatch_async(dispatch_get_main_queue(), ^{
      laufey_common::SetDockMenuMac(nil);
    });
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    // window_id = 0 because the dock menu is app-scoped.
    NSMenu* menu = laufey_common::BuildNSMenuFromValue(
        menu_template, api, on_click, on_click_data, 0);
    laufey_common::SetDockMenuMac(menu);
  });
}

void WKWebViewBackend::SetDockVisible(bool visible) {
  laufey_common::SetDockVisibleMac(visible);
}

void WKWebViewBackend::SetDockReopenHandler(laufey_dock_reopen_fn handler,
                                            void* user_data) {
  laufey_common::SetDockReopenHandlerMac(handler, user_data);
}

// --- Tray / status-bar icon (macOS) ---
//
// Thin trampolines over backend-common/src/tray_mac.mm.

uint32_t WKWebViewBackend::CreateTrayIcon() {
  return laufey_common::CreateTrayIconMac();
}

void WKWebViewBackend::DestroyTrayIcon(uint32_t tray_id) {
  laufey_common::DestroyTrayIconMac(tray_id);
}

void WKWebViewBackend::SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                                   size_t len) {
  laufey_common::SetTrayIconMac(tray_id, png_bytes, len);
}

void WKWebViewBackend::SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                                       size_t len) {
  laufey_common::SetTrayIconDarkMac(tray_id, png_bytes, len);
}

bool WKWebViewBackend::GetTrayIconBounds(uint32_t tray_id, int* x, int* y,
                                         int* width, int* height) {
  return laufey_common::GetTrayIconBoundsMac(tray_id, x, y, width, height);
}

void WKWebViewBackend::SetTrayDoubleClickHandler(uint32_t tray_id,
                                                 laufey_tray_click_fn handler,
                                                 void* user_data) {
  laufey_common::SetTrayDoubleClickHandlerMac(tray_id, handler, user_data);
}

void WKWebViewBackend::SetTrayTooltip(uint32_t tray_id,
                                      const char* tooltip_or_null) {
  laufey_common::SetTrayTooltipMac(tray_id, tooltip_or_null);
}

void WKWebViewBackend::SetTrayMenu(uint32_t tray_id,
                                   laufey_value_t* menu_template,
                                   const laufey_backend_api_t* api,
                                   laufey_menu_click_fn on_click,
                                   void* on_click_data) {
  laufey_common::SetTrayMenuMac(tray_id, menu_template, api, on_click,
                                on_click_data);
}

void WKWebViewBackend::SetTrayClickHandler(uint32_t tray_id,
                                           laufey_tray_click_fn handler,
                                           void* user_data) {
  laufey_common::SetTrayClickHandlerMac(tray_id, handler, user_data);
}
// --- Notifications (macOS WebView) ---
//
// Thin trampolines over backend-common/src/notifications_mac.mm
// (UNUserNotificationCenter-backed). Migrated from NSUserNotification
// (deprecated in macOS 11) to align with the CEF backend.

uint32_t WKWebViewBackend::ShowNotification(
    laufey_value_t* options, const laufey_backend_api_t* api,
    laufey_notification_event_fn on_event, void* user_data) {
  laufey_common::NotificationOptions opts =
      laufey_common::ParseNotificationOptions(options, api);
  return laufey_common::ShowNotificationMac(opts, on_event, user_data);
}

void WKWebViewBackend::CloseNotification(uint32_t notification_id) {
  laufey_common::CloseNotificationMac(notification_id);
}

// --- Permissions (UNUserNotificationCenter) ---
//
// Mirrors cef/src/runtime_loader_mac.mm — the process posts notifications
// via NSUserNotification today, but authorization is owned by
// UNUserNotificationCenter (the modern API). Asking via UN here is
// correct regardless of what posts the banner: macOS routes both APIs
// through the same per-bundle authorization record. The webview backend
// targets the *process*, not the WKWebView — runtime-initiated
// notifications are app-scoped, not page-scoped.

// Permissions: thin trampolines over backend-common/src/permissions_mac.mm.

void WKWebViewBackend::QueryPermission(int kind,
                                       laufey_permission_callback_fn cb,
                                       void* user_data) {
  laufey_common::QueryPermissionMac(kind, cb, user_data);
}

void WKWebViewBackend::RequestPermission(int kind,
                                         laufey_permission_callback_fn cb,
                                         void* user_data) {
  laufey_common::RequestPermissionMac(kind, cb, user_data);
}

LaufeyBackend* CreateLaufeyBackend() {
  return new WKWebViewBackend();
}
