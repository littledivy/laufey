// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#include "app.h"
#include "runtime_loader.h"
#include "laufey_backend_common.h"
#include "laufey_external_links.h"
#include "scheme_handler.h"

#include <iostream>

#ifdef __linux__
#include <gtk/gtk.h>
#endif

#ifdef __APPLE__
// Defined in runtime_loader_mac.mm
struct NativeDialogResult {
  bool confirmed;
  std::string text;
};
NativeDialogResult ShowNativeJSDialog_Mac(int type, const std::string& message,
                                          const std::string& default_text);
#endif

#include "include/base/cef_callback.h"
#include "include/cef_browser.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

std::string g_runtime_path;
std::string g_app_id;
std::queue<uint32_t> g_pending_laufey_ids;

namespace {
LaufeyHandler* g_handler = nullptr;
}

// LaufeyWindowDelegate implementation

void LaufeyWindowDelegate::OnWindowCreated(CefRefPtr<CefWindow> window) {
  window->AddChildView(browser_view_);

  // Register native window for event routing. Non-activating panels
  // (LAUFEY_WINDOW_FLAG_NO_ACTIVATE) are reconfigured before the first Show()
  // so they float without stealing focus from the foreground app.
  bool no_activate = (flags_ & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0;
  CefWindowHandle handle = window->GetWindowHandle();
  if (handle && laufey_id_ > 0) {
#if defined(__APPLE__)
    if (no_activate) {
      ConfigureNSWindowAsPanelForCefHandle(handle);
    }
    if ((flags_ & LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR) != 0) {
      ConfigureNSWindowTransparentTitlebarForCefHandle(handle);
    }
    RegisterNSWindowForCefHandle(handle, laufey_id_);
#elif defined(_WIN32)
    if (no_activate) {
      ConfigureWin32WindowAsPanel((void*)handle);
    }
    RuntimeLoader::GetInstance()->RegisterNativeHandle((void*)(uintptr_t)handle,
                                                       laufey_id_);
#elif defined(__linux__)
    if (no_activate) {
      ConfigureLinuxWindowAsPanel(handle);
    }
    RuntimeLoader::GetInstance()->RegisterNativeHandle((void*)(uintptr_t)handle,
                                                       laufey_id_);
    MonitorLinuxWindowEvents(handle);
#endif
  }

  window->Show();
  InstallNativeMouseMonitor();
}

bool LaufeyWindowDelegate::IsFrameless(CefRefPtr<CefWindow> window) {
  return (flags_ & LAUFEY_WINDOW_FLAG_FRAMELESS) != 0;
}

cef_state_t LaufeyWindowDelegate::AcceptsFirstMouse(
    CefRefPtr<CefWindow> window) {
  return (flags_ & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) ? STATE_ENABLED
                                                   : STATE_DEFAULT;
}

#if defined(__linux__)
void LaufeyWindowDelegate::OnWindowActivationChanged(
    CefRefPtr<CefWindow> window, bool active) {
  if (laufey_id_ > 0) {
    RuntimeLoader::GetInstance()->DispatchFocusedEvent(laufey_id_, active);
  }
}

bool LaufeyWindowDelegate::GetLinuxWindowProperties(
    CefRefPtr<CefWindow> window, CefLinuxWindowProperties& properties) {
  if (g_app_id.empty()) {
    return false;
  }
  // Same id for Wayland's app_id and X11's WM_CLASS (both class and name) so
  // the window matches the installed `<g_app_id>.desktop` under either backend.
  CefString(&properties.wayland_app_id) = g_app_id;
  CefString(&properties.wm_class_class) = g_app_id;
  CefString(&properties.wm_class_name) = g_app_id;
  return true;
}
#endif

void LaufeyWindowDelegate::OnWindowDestroyed(CefRefPtr<CefWindow> window) {
  // Unregister native window
  CefWindowHandle handle = window->GetWindowHandle();
  if (handle) {
#ifdef __APPLE__
    UnregisterNSWindowForCefHandle(handle);
#else
    RuntimeLoader::GetInstance()->UnregisterNativeHandle(
        (void*)(uintptr_t)handle);
#endif
  }
  if (laufey_id_ > 0) {
    RuntimeLoader::GetInstance()->UnregisterBrowser(laufey_id_);
  }
  RemoveNativeMouseMonitor();
  browser_view_ = nullptr;
}

bool LaufeyWindowDelegate::CanClose(CefRefPtr<CefWindow> window) {
  // The close-requested negotiation lives here, not in DoClose: laufey's
  // Views-hosted browsers run the default Chrome runtime style, and CEF
  // only calls CefLifeSpanHandler::DoClose for Alloy-style browsers (see
  // include/cef_life_span_handler.h) — a DoClose-based dispatch would
  // simply never fire. CanClose runs for every close attempt on the
  // CefWindow, user- and code-initiated alike; programmatic closes
  // (close_window(), app quit) mark themselves close-allowed first so they
  // skip the negotiation instead of re-deferring forever.
  auto* loader = RuntimeLoader::GetInstance();
  if (laufey_id_ > 0 && !loader->IsCloseAllowed(laufey_id_) &&
      !loader->DispatchCloseRequestedEvent(laufey_id_)) {
    // A registered handler defers the close: the app decides later, out of
    // band, by calling close_window().
    return false;
  }
  CefRefPtr<CefBrowser> browser = browser_view_->GetBrowser();
  return browser ? browser->GetHost()->TryCloseBrowser() : true;
}

CefSize LaufeyWindowDelegate::GetPreferredSize(CefRefPtr<CefView> view) {
  return CefSize(800, 600);
}

LaufeyHandler::LaufeyHandler() {
  g_handler = this;
}

LaufeyHandler::~LaufeyHandler() {
  g_handler = nullptr;
}

LaufeyHandler* LaufeyHandler::GetInstance() {
  return g_handler;
}

void LaufeyHandler::OnAfterCreated(CefRefPtr<CefBrowser> browser) {
  CEF_REQUIRE_UI_THREAD();
  browser_list_.push_back(browser);

  auto* loader = RuntimeLoader::GetInstance();
  if (!g_pending_laufey_ids.empty()) {
    uint32_t laufey_id = g_pending_laufey_ids.front();
    g_pending_laufey_ids.pop();
    loader->RegisterBrowser(laufey_id, browser);
  }
}

bool LaufeyHandler::OnBeforePopup(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int popup_id,
    const CefString& target_url, const CefString& target_frame_name,
    WindowOpenDisposition target_disposition, bool user_gesture,
    const CefPopupFeatures& popupFeatures, CefWindowInfo& windowInfo,
    CefRefPtr<CefClient>& client, CefBrowserSettings& settings,
    CefRefPtr<CefDictionaryValue>& extra_info, bool* no_javascript_access) {
  CEF_REQUIRE_UI_THREAD();
  // `target="_blank"` / `window.open()` aren't seen by the page's Navigation
  // API listener. Cancel the popup and route http(s) destinations to the OS
  // browser; return true to prevent the new browser from being created.
  std::string url = target_url.ToString();
  if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) {
    LaufeyOpenExternalURL(url);
  }
  return true;
}

bool LaufeyHandler::DoClose(CefRefPtr<CefBrowser> browser) {
  CEF_REQUIRE_UI_THREAD();
  // No close-requested dispatch here: it lives in
  // LaufeyWindowDelegate::CanClose, because Chrome-runtime-style browsers
  // (laufey's default) never receive a DoClose call at all.
  if (browser_list_.size() == 1) {
    is_closing_ = true;
  }
  return false;
}

void LaufeyHandler::OnBeforeClose(CefRefPtr<CefBrowser> browser) {
  CEF_REQUIRE_UI_THREAD();

  for (auto it = browser_list_.begin(); it != browser_list_.end(); ++it) {
    if ((*it)->IsSame(browser)) {
      browser_list_.erase(it);
      break;
    }
  }
  if (browser_list_.empty()) {
#if defined(__APPLE__)
    // macOS runs [NSApp run] (external_message_pump); stop that instead.
    LaufeyQuitMainLoopMac();
#else
    CefQuitMessageLoop();
#endif
  }
}

void LaufeyHandler::OnTitleChange(CefRefPtr<CefBrowser> browser,
                                  const CefString& title) {
  CEF_REQUIRE_UI_THREAD();
  // Don't let the page's document.title (or the URL, which CEF falls back to
  // when the document has no <title>) clobber a title the embedder set
  // explicitly via the C API.
  auto* loader = RuntimeLoader::GetInstance();
  uint32_t wid = loader ? loader->GetLaufeyIdForBrowser(browser) : 0;
  if (wid > 0 && loader->HasExplicitTitle(wid)) {
    return;
  }
  if (auto browser_view = CefBrowserView::GetForBrowser(browser)) {
    if (auto window = browser_view->GetWindow()) {
      window->SetTitle(title);
    }
  }
}

bool LaufeyHandler::OnBeforeDownload(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefDownloadItem> download_item,
    const CefString& suggested_name,
    CefRefPtr<CefBeforeDownloadCallback> callback) {
  CEF_REQUIRE_UI_THREAD();
  // A webview has no download UI of its own; without a handler CEF cancels
  // page-triggered downloads outright. Show CEF's native "Save As" dialog so
  // the user picks the location. Leave the path blank: CEF seeds the dialog
  // with the server's suggested name, starting in the system temp directory.
  callback->Continue(CefString(), /*show_dialog=*/true);
  return true;
}

void LaufeyHandler::OnDraggableRegionsChanged(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    const std::vector<CefDraggableRegion>& regions) {
  CEF_REQUIRE_UI_THREAD();
  // Apply the page's `-webkit-app-region` rectangles to the window so those
  // areas drag the OS window (the rest stays interactive). Lets a web toolbar
  // in the transparent title bar behave like a native one.
  if (auto browser_view = CefBrowserView::GetForBrowser(browser)) {
    if (auto window = browser_view->GetWindow()) {
      window->SetDraggableRegions(regions);
    }
  }
}

// Keyboard mapping lives in backend-common (laufey_common::VkToKey / VkToCode).
// CEF normalizes every platform's key events to Windows VK codes, so the
// same table works here.

bool LaufeyHandler::OnKeyEvent(CefRefPtr<CefBrowser> browser,
                               const CefKeyEvent& event,
                               CefEventHandle os_event) {
  int state;
  if (event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN) {
    state = LAUFEY_KEY_PRESSED;
  } else if (event.type == KEYEVENT_KEYUP) {
    state = LAUFEY_KEY_RELEASED;
  } else {
    return false;
  }

  uint32_t modifiers = 0;
  if (event.modifiers & EVENTFLAG_SHIFT_DOWN)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (event.modifiers & EVENTFLAG_CONTROL_DOWN)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (event.modifiers & EVENTFLAG_ALT_DOWN)
    modifiers |= LAUFEY_MOD_ALT;
  if (event.modifiers & EVENTFLAG_COMMAND_DOWN)
    modifiers |= LAUFEY_MOD_META;

  std::string key = laufey_common::VkToKey(event.windows_key_code,
                                           event.character, false, false);
  std::string code = laufey_common::VkToCode(event.windows_key_code, false, 0);

  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
      wid, state, key.c_str(), code.c_str(), modifiers, false);

  return false;  // Don't consume the event — let CEF handle it too
}

bool LaufeyHandler::OnJSDialog(CefRefPtr<CefBrowser> browser,
                               const CefString& origin_url,
                               JSDialogType dialog_type,
                               const CefString& message_text,
                               const CefString& default_prompt_text,
                               CefRefPtr<CefJSDialogCallback> callback,
                               bool& suppress_message) {
  CEF_REQUIRE_UI_THREAD();
  std::string msg = message_text.ToString();

#ifdef _WIN32
  // Get the native window handle from CEF Views
  HWND hwnd = nullptr;
  if (auto bv = CefBrowserView::GetForBrowser(browser)) {
    if (auto win = bv->GetWindow()) {
      hwnd = win->GetWindowHandle();
    }
  }

  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    std::wstring wmsg(msg.begin(), msg.end());
    MessageBoxW(hwnd, wmsg.c_str(), L"Alert", MB_OK | MB_ICONINFORMATION);
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    std::wstring wmsg(msg.begin(), msg.end());
    int result = MessageBoxW(hwnd, wmsg.c_str(), L"Confirm",
                             MB_OKCANCEL | MB_ICONQUESTION);
    callback->Continue(result == IDOK, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    std::wstring wmsg(msg.begin(), msg.end());
    int result = MessageBoxW(hwnd, wmsg.c_str(), L"Prompt",
                             MB_OKCANCEL | MB_ICONQUESTION);
    callback->Continue(result == IDOK, default_prompt_text);
    return true;
  }
#elif defined(__APPLE__)
  // macOS: use native NSAlert via helper in runtime_loader_mac.mm
  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    ShowNativeJSDialog_Mac(0, msg, "");
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    auto result = ShowNativeJSDialog_Mac(1, msg, "");
    callback->Continue(result.confirmed, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    auto result =
        ShowNativeJSDialog_Mac(2, msg, default_prompt_text.ToString());
    callback->Continue(result.confirmed, result.text);
    return true;
  }
#elif defined(__linux__)
  // Linux: use GTK dialogs
  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                               GTK_BUTTONS_OK, "%s", msg.c_str());
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", msg.c_str());
    gint result = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    callback->Continue(result == GTK_RESPONSE_OK, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    std::string defaultText = default_prompt_text.ToString();
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", msg.c_str());
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), defaultText.c_str());
    gtk_container_add(GTK_CONTAINER(content), entry);
    gtk_widget_show(entry);
    gint result = gtk_dialog_run(GTK_DIALOG(dlg));
    std::string resultText =
        (result == GTK_RESPONSE_OK) ? gtk_entry_get_text(GTK_ENTRY(entry)) : "";
    gtk_widget_destroy(dlg);
    callback->Continue(result == GTK_RESPONSE_OK, resultText);
    return true;
  }
#endif

  return false;
}

bool LaufeyHandler::OnBeforeUnloadDialog(
    CefRefPtr<CefBrowser> browser, const CefString& message_text,
    bool is_reload, CefRefPtr<CefJSDialogCallback> callback) {
  callback->Continue(true, "");
  return true;
}

void LaufeyHandler::CloseAllBrowsers(bool force_close) {
  if (!CefCurrentlyOn(TID_UI)) {
    CefPostTask(TID_UI, base::BindOnce(&LaufeyHandler::CloseAllBrowsers, this,
                                       force_close));
    return;
  }
  // App-level quit: mark every window close-allowed so CanClose skips the
  // close-requested negotiation -- quit is deliberately not interceptable
  // by a window's on_close hook. Note CloseBrowser(force_close=true) only
  // skips the beforeunload/unload prompt (see include/cef_browser.h); it
  // does NOT bypass CanClose or DoClose, which is why the marks are needed.
  // is_closing_ doubles as terminate:'s reentry guard against a second quit
  // attempt while the closes are in flight; with the negotiation skipped
  // the quit always completes, so latching it is safe.
  auto* loader = RuntimeLoader::GetInstance();
  if (force_close) {
    is_closing_ = true;
    for (const auto& browser : browser_list_) {
      uint32_t wid = loader->GetLaufeyIdForBrowser(browser);
      if (wid > 0) {
        loader->MarkCloseAllowed(wid);
      }
    }
  }
  for (const auto& browser : browser_list_) {
    browser->GetHost()->CloseBrowser(force_close);
  }
}

bool LaufeyHandler::OnProcessMessageReceived(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    CefProcessId source_process, CefRefPtr<CefProcessMessage> message) {
  CEF_REQUIRE_UI_THREAD();

  const std::string& name = message->GetName().ToString();

  if (name == "laufey_call") {
    // Defense in depth: even though the renderer only installs the bridge in
    // the main frame, a compromised renderer could forge a laufey_call from a
    // sub-frame. Frame provenance is discarded once dispatched to the runtime
    // (only the browser maps to a window id), so drop anything that is not the
    // main frame here.
    if (!frame || !frame->IsMain()) {
      return true;
    }

    CefRefPtr<CefListValue> args = message->GetArgumentList();
    uint64_t call_id = static_cast<uint64_t>(args->GetDouble(0));
    std::string method_path = args->GetString(1).ToString();
    CefRefPtr<CefListValue> callArgs = args->GetList(2);

    // Reserved bridge call from the injected external-link interceptor
    // (laufey_external_links.h): open the URL in the OS browser instead of
    // forwarding to the runtime, then resolve the page-side promise.
    if (method_path == LAUFEY_OPEN_EXTERNAL_METHOD) {
      if (callArgs && callArgs->GetSize() > 0 &&
          callArgs->GetType(0) == VTYPE_STRING) {
        std::string url = callArgs->GetString(0).ToString();
        if (!url.empty()) {
          LaufeyOpenExternalURL(url);
        }
      }
      CefRefPtr<CefProcessMessage> reply =
          CefProcessMessage::Create("laufey_response");
      CefRefPtr<CefListValue> replyArgs = reply->GetArgumentList();
      replyArgs->SetDouble(0, static_cast<double>(call_id));
      replyArgs->SetNull(1);
      replyArgs->SetString(2, "");
      frame->SendProcessMessage(PID_RENDERER, reply);
      return true;
    }

    uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
    RuntimeLoader::GetInstance()->OnJsCall(wid, call_id, method_path, callArgs);
    return true;
  }

  if (name == "laufey_eval_result") {
    CefRefPtr<CefListValue> args = message->GetArgumentList();
    uint64_t eval_id = static_cast<uint64_t>(args->GetDouble(0));
    CefRefPtr<CefValue> result = args->GetValue(1);
    std::string error = args->GetString(2).ToString();
    RuntimeLoader::GetInstance()->HandleEvalResult(eval_id, result, error);
    return true;
  }

  return false;
}

void LaufeyApp::OnRegisterCustomSchemes(
    CefRawPtr<CefSchemeRegistrar> registrar) {
  registrar->AddCustomScheme(
      LAUFEY_APP_SCHEME, CEF_SCHEME_OPTION_STANDARD | CEF_SCHEME_OPTION_SECURE |
                             CEF_SCHEME_OPTION_CORS_ENABLED |
                             CEF_SCHEME_OPTION_FETCH_ENABLED);
}

void LaufeyApp::OnContextInitialized() {
  CEF_REQUIRE_UI_THREAD();

  // Create the handler and keep it alive for the lifetime of the app.
  // Backend_CreateWindow uses LaufeyHandler::GetInstance() from the runtime
  // thread, so the handler must outlive this function scope.
  static CefRefPtr<LaufeyHandler> handler(new LaufeyHandler());

  if (!g_runtime_path.empty()) {
    if (!RuntimeLoader::GetInstance()->Load(g_runtime_path)) {
      std::cerr << "Failed to load runtime, exiting" << std::endl;
      CefQuitMessageLoop();
      return;
    }
    // Defer Start() to the next message loop iteration. OnContextInitialized
    // runs during CefInitialize(), before CefRunMessageLoop() has started.
    // The runtime thread's Backend_CreateWindow posts CefPostTasks to the UI
    // thread and blocks until they complete — this deadlocks if the message
    // loop isn't running yet.
    CefPostTask(TID_UI, base::BindOnce(
                            []() { RuntimeLoader::GetInstance()->Start(); }));
  } else {
    // No runtime: create a default window for demo
    uint32_t laufey_id = RuntimeLoader::GetInstance()->AllocateWindowId();
    g_pending_laufey_ids.push(laufey_id);
    CefBrowserSettings browser_settings;
    CefRefPtr<CefBrowserView> browser_view = CefBrowserView::CreateBrowserView(
        handler, "https://example.com", browser_settings, nullptr, nullptr,
        nullptr);
    CefWindow::CreateTopLevelWindow(
        new LaufeyWindowDelegate(browser_view, laufey_id));
  }
}
