// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#include "runtime_loader.h"
#include "laufey_backend_common.h"
#include "laufey_json.h"
#include "init_script.h"
#include <win32_menu.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl.h>

// windows.h defines CreateWindow as a macro which conflicts with
// LaufeyBackend::CreateWindow
#undef CreateWindow

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "windowscodecs.lib")

// WebView2 headers
#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"

#include <shlwapi.h>

#include <iostream>
#include <string>
#include <map>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <functional>

using namespace Microsoft::WRL;

namespace keyboard {

// VK → W3C key/code mapping lives in backend-common
// (laufey_common::VkToKey / VkToCode). These thin wrappers extract
// the Windows-only state (GetKeyState / lParam scancode) and forward.
inline std::string VirtualKeyToKey(WPARAM vk, LPARAM /*lParam*/) {
  bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  bool caps = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
  return laufey_common::VkToKey(static_cast<int>(vk), 0, shift, caps);
}

inline std::string VirtualKeyToCode(WPARAM vk, LPARAM lParam) {
  bool is_extended = (lParam & (1 << 24)) != 0;
  uint32_t scancode = static_cast<uint32_t>((lParam >> 16) & 0xFF);
  return laufey_common::VkToCode(static_cast<int>(vk), is_extended, scancode);
}

inline uint32_t GetLaufeyModifiers() {
  uint32_t modifiers = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (GetKeyState(VK_CONTROL) & 0x8000)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (GetKeyState(VK_MENU) & 0x8000)
    modifiers |= LAUFEY_MOD_ALT;
  if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000)
    modifiers |= LAUFEY_MOD_META;
  return modifiers;
}

}  // namespace keyboard

using laufey_common::Utf8ToWide;
using laufey_common::WideToUtf8;

// HWND → laufey_id mapping
static std::map<HWND, uint32_t> g_hwnd_to_laufey_id;
static std::recursive_mutex g_hwnd_mutex;

static uint32_t LaufeyIdForHwnd(HWND hwnd) {
  if (!hwnd)
    return 0;
  std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
  auto it = g_hwnd_to_laufey_id.find(hwnd);
  return it != g_hwnd_to_laufey_id.end() ? it->second : 0;
}

// Per-window state
struct WinWindowState {
  uint32_t window_id;
  HWND hwnd;
  ComPtr<ICoreWebView2Controller> controller;
  ComPtr<ICoreWebView2> webview;
  bool webview_ready = false;
  std::wstring pending_url;
  std::wstring pending_title;
};

// Custom window message for UI tasks
#define WM_UI_TASK (WM_USER + 1)

struct UiTaskData {
  void (*task)(void*);
  void* data;
};

// ============================================================================
// Custom app:// scheme handling (in-process transport)
// ============================================================================

namespace {

std::wstring SchemeUtf8ToWide(const std::string& s) {
  if (s.empty())
    return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                              nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0],
                      n);
  return w;
}

std::string SchemeWideToUtf8(LPCWSTR s) {
  if (!s)
    return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return std::string();
  std::string out(n - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n, nullptr, nullptr);
  return out;
}

// Buffered exchange: the response is collected, then a single
// WebResourceResponse is created and the deferral completed on the UI thread.
class WinSchemeExchange : public SchemeExchangeBase {
 public:
  WinSchemeExchange(ComPtr<ICoreWebView2Environment> env,
                    ComPtr<ICoreWebView2WebResourceRequestedEventArgs> args,
                    ComPtr<ICoreWebView2Deferral> deferral,
                    std::vector<uint8_t> request_body)
      : env_(std::move(env)),
        args_(std::move(args)),
        deferral_(std::move(deferral)),
        request_body_(std::move(request_body)) {}

  intptr_t ReadRequestBody(uint8_t* buf, size_t cap) override {
    if (cap == 0)
      return 0;
    size_t remaining = request_body_.size() - req_cursor_;
    if (remaining == 0)
      return 0;
    size_t n = (std::min)(cap, remaining);
    memcpy(buf, request_body_.data() + req_cursor_, n);
    req_cursor_ += n;
    return static_cast<intptr_t>(n);
  }

  void Begin(int status, const char* headers, size_t headers_len) override {
    status_ = status;
    headers_ = LaufeyParseFlatHeaders(headers, headers_len);
  }

  intptr_t WriteResponse(const uint8_t* buf, size_t len) override {
    response_body_.insert(response_body_.end(), buf, buf + len);
    return static_cast<intptr_t>(len);
  }

  void Finish() override {
    // WebView2 objects are single-threaded; complete on the UI thread.
    RuntimeLoader::GetInstance()->GetBackend()->PostUiTask(
        &WinSchemeExchange::CompleteOnUi, this);
  }

 private:
  static void CompleteOnUi(void* data) {
    auto* self = static_cast<WinSchemeExchange*>(data);
    self->Complete();
    delete self;
  }

  void Complete() {
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(
        response_body_.empty() ? nullptr : response_body_.data(),
        static_cast<UINT>(response_body_.size())));
    std::wstring headers_w;
    for (const auto& [k, v] : headers_) {
      headers_w += SchemeUtf8ToWide(k) + L": " + SchemeUtf8ToWide(v) + L"\r\n";
    }
    ComPtr<ICoreWebView2WebResourceResponse> response;
    if (env_) {
      env_->CreateWebResourceResponse(stream.Get(), status_, L"OK",
                                      headers_w.c_str(), &response);
      if (response)
        args_->put_Response(response.Get());
    }
    deferral_->Complete();
  }

  ComPtr<ICoreWebView2Environment> env_;
  ComPtr<ICoreWebView2WebResourceRequestedEventArgs> args_;
  ComPtr<ICoreWebView2Deferral> deferral_;
  std::vector<uint8_t> request_body_;
  size_t req_cursor_ = 0;
  int status_ = 200;
  std::vector<std::pair<std::string, std::string>> headers_;
  std::vector<uint8_t> response_body_;
};

HRESULT HandleAppResourceRequested(
    ComPtr<ICoreWebView2Environment> env,
    ICoreWebView2WebResourceRequestedEventArgs* args) {
  // This runs inside a WebView2 COM event callback. A C++ exception unwinding
  // back through WebView2's (non-EH) frames would reach std::terminate and
  // crash the whole process — on Windows that surfaces as exit code
  // 0xc0000409 (STATUS_STACK_BUFFER_OVERRUN). Contain everything here.
  try {
    ComPtr<ICoreWebView2WebResourceRequest> request;
    if (FAILED(args->get_Request(&request)) || !request)
      return S_OK;

    LPWSTR uri_raw = nullptr;
    request->get_Uri(&uri_raw);
    LPWSTR method_raw = nullptr;
    request->get_Method(&method_raw);
    std::string url = SchemeWideToUtf8(uri_raw);
    std::string method = method_raw ? SchemeWideToUtf8(method_raw) : "GET";
    if (uri_raw)
      CoTaskMemFree(uri_raw);
    if (method_raw)
      CoTaskMemFree(method_raw);

    std::vector<std::pair<std::string, std::string>> headers;
    ComPtr<ICoreWebView2HttpRequestHeaders> req_headers;
    if (SUCCEEDED(request->get_Headers(&req_headers)) && req_headers) {
      ComPtr<ICoreWebView2HttpHeadersCollectionIterator> it;
      if (SUCCEEDED(req_headers->GetIterator(&it)) && it) {
        BOOL has_current = FALSE;
        while (SUCCEEDED(it->get_HasCurrentHeader(&has_current)) &&
               has_current) {
          LPWSTR name = nullptr;
          LPWSTR value = nullptr;
          if (SUCCEEDED(it->GetCurrentHeader(&name, &value))) {
            headers.emplace_back(SchemeWideToUtf8(name),
                                 SchemeWideToUtf8(value));
            if (name)
              CoTaskMemFree(name);
            if (value)
              CoTaskMemFree(value);
          }
          BOOL has_next = FALSE;
          if (FAILED(it->MoveNext(&has_next)) || !has_next)
            break;
        }
      }
    }

    std::vector<uint8_t> body;
    ComPtr<IStream> content;
    if (SUCCEEDED(request->get_Content(&content)) && content) {
      uint8_t chunk[16 * 1024];
      ULONG read = 0;
      while (SUCCEEDED(content->Read(chunk, sizeof(chunk), &read)) &&
             read > 0) {
        body.insert(body.end(), chunk, chunk + read);
      }
    }

    ComPtr<ICoreWebView2Deferral> deferral;
    args->GetDeferral(&deferral);

    std::string flat = LaufeyFlattenHeaders(headers);
    // window_id is unused by the desktop bridge (single named channel).
    auto* exchange =
        new WinSchemeExchange(env, args, deferral, std::move(body));
    RuntimeLoader::GetInstance()->DispatchSchemeRequest(0, exchange, method,
                                                        url, flat);
    return S_OK;
  } catch (...) {
    return S_OK;
  }
}

}  // namespace

// ============================================================================
// Downloads
// ============================================================================

// Show the OS save dialog seeded with `suggested_name`. Returns true when the
// dialog could be shown; `out_path` is empty when the user cancelled. MUST run
// on the UI thread: it is called from the WebView2 DownloadStarting callback,
// which is delivered there.
static bool ShowSaveDialog(HWND parent, const std::wstring& suggested_name,
                           std::wstring& out_path) {
  out_path.clear();
  ComPtr<IFileSaveDialog> dialog;
  HRESULT hr =
      CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                       __uuidof(IFileSaveDialog),
                       reinterpret_cast<void**>(dialog.GetAddressOf()));
  if (FAILED(hr) || !dialog) {
    return false;
  }

  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM |
                     FOS_NOREADONLYRETURN);
  // Same title as the Linux chooser; macOS keeps NSSavePanel's default.
  dialog->SetTitle(L"Save As");
  if (!suggested_name.empty()) {
    dialog->SetFileName(suggested_name.c_str());
  }

  // Cancel returns HRESULT_FROM_WIN32(ERROR_CANCELLED): the dialog was shown,
  // the user just dismissed it.
  if (FAILED(dialog->Show(parent))) {
    return true;
  }

  ComPtr<IShellItem> item;
  if (FAILED(dialog->GetResult(&item)) || !item) {
    return true;
  }
  PWSTR chosen = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen)) || !chosen) {
    return true;
  }
  out_path.assign(chosen);
  CoTaskMemFree(chosen);
  return true;
}

// ============================================================================
// WebView2 Backend
// ============================================================================

class WebView2Backend;
static WebView2Backend* g_win_backend = nullptr;

class WebView2Backend : public LaufeyBackend {
 public:
  WebView2Backend();
  ~WebView2Backend() override;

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
    return laufey_common::ClipboardReadTextWin();
  }
  void WriteClipboardText(const std::string& text) override {
    laufey_common::ClipboardWriteTextWin(text);
  }

  void BounceDock(int type) override;
  void SetDockBadge(const char* badge_or_null) override;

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

  // Shell_NotifyIcon balloons have no permission model — always granted.
  void QueryPermission(int kind, laufey_permission_callback_fn cb,
                       void* user_data) override {
    laufey_common::QueryPermissionStub(kind, cb, user_data);
  }
  void RequestPermission(int kind, laufey_permission_callback_fn cb,
                         void* user_data) override {
    laufey_common::RequestPermissionStub(kind, cb, user_data);
  }

  void HandleJsMessage(uint32_t window_id, const std::wstring& json);

 private:
  WinWindowState* GetWindow(uint32_t window_id);
  void InitializeWebViewForWindow(uint32_t window_id, HWND hwnd);
  // Creates the WebView2 environment for a window. When `with_app_scheme` is
  // true the in-process "app://" custom scheme is registered; if that makes
  // environment creation fail it retries once with the scheme disabled so the
  // window still opens (only the app:// transport is lost).
  void CreateEnvironmentForWindow(uint32_t window_id, HWND hwnd,
                                  bool with_app_scheme);
  // Wires up the controller, init script, message + scheme handlers once the
  // environment is ready. `app_scheme_enabled` reflects whether the "app://"
  // scheme was registered on the environment.
  void OnEnvironmentReady(uint32_t window_id, HWND hwnd,
                          ICoreWebView2Environment* env,
                          bool app_scheme_enabled);
  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam,
                                     LPARAM lParam);

  // Marshal `task` onto the UI thread — the one that ran CoInitializeEx and
  // pumps the message loop in Run(). WebView2 is single-threaded-apartment:
  // every CreateCoreWebView2* call and every webview/controller method MUST
  // run there, and its async completion callbacks are only delivered while
  // that thread pumps messages. The runtime (and thus the C-ABI calls that
  // reach this backend) runs on a separate thread, so without this the
  // WebView2 environment fails to initialize (CO_E_NOTINITIALIZED) or its
  // controller callback never fires and the window stays blank. Runs `task`
  // inline when already on the UI thread.
  void RunOnUiThread(std::function<void()> task);

  // Like RunOnUiThread, but blocks until the task has run. For calls whose
  // arguments only outlive the call itself (e.g. a caller-owned
  // laufey_value_t*). Callers must not hold locks that UI-thread message
  // handlers also take.
  void RunOnUiThreadSync(std::function<void()> task);

  std::map<uint32_t, WinWindowState> windows_;
  std::recursive_mutex windows_mutex_;
  bool class_registered_ = false;
  // Thread that constructs the backend (== WinMain / the message-loop thread).
  DWORD ui_thread_id_ = 0;
  // Message-only window owned by the UI thread used to receive marshaled
  // tasks even before the first real window exists.
  HWND dispatcher_hwnd_ = nullptr;
};

LRESULT CALLBACK WebView2Backend::WindowProc(HWND hwnd, UINT msg, WPARAM wParam,
                                             LPARAM lParam) {
  uint32_t wid = LaufeyIdForHwnd(hwnd);

  switch (msg) {
    case WM_SIZE: {
      if (g_win_backend && wid > 0) {
        std::lock_guard<std::recursive_mutex> lock(
            g_win_backend->windows_mutex_);
        auto* state = g_win_backend->GetWindow(wid);
        if (state && state->controller) {
          RECT bounds;
          GetClientRect(hwnd, &bounds);
          state->controller->put_Bounds(bounds);
        }
      }
      if (wid > 0) {
        RECT rect;
        GetClientRect(hwnd, &rect);
        RuntimeLoader::GetInstance()->DispatchResizeEvent(
            wid, rect.right - rect.left, rect.bottom - rect.top);
      }
      return 0;
    }
    case WM_MOVE:
      if (wid > 0) {
        RuntimeLoader::GetInstance()->DispatchMoveEvent(
            wid, (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam));
      }
      return 0;
    case WM_SETFOCUS:
      if (wid > 0)
        RuntimeLoader::GetInstance()->DispatchFocusedEvent(wid, 1);
      return 0;
    case WM_KILLFOCUS:
      if (wid > 0)
        RuntimeLoader::GetInstance()->DispatchFocusedEvent(wid, 0);
      return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP: {
      if (wid == 0)
        break;
      int state = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                   msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN)
                      ? LAUFEY_MOUSE_PRESSED
                      : LAUFEY_MOUSE_RELEASED;
      int button;
      switch (msg) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_LEFT;
          break;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_RIGHT;
          break;
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_MIDDLE;
          break;
        default:
          button = (GET_XBUTTON_WPARAM(wParam) == XBUTTON1)
                       ? LAUFEY_MOUSE_BUTTON_BACK
                       : LAUFEY_MOUSE_BUTTON_FORWARD;
          break;
      }
      double x = static_cast<double>(GET_X_LPARAM(lParam));
      double y = static_cast<double>(GET_Y_LPARAM(lParam));
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      RuntimeLoader::GetInstance()->DispatchMouseClickEvent(wid, state, button,
                                                            x, y, modifiers, 1);
      break;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      if (wid == 0)
        break;
      std::string key = keyboard::VirtualKeyToKey(wParam, lParam);
      std::string code = keyboard::VirtualKeyToCode(wParam, lParam);
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      bool repeat = (lParam & (1 << 30)) != 0;
      RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
          wid, LAUFEY_KEY_PRESSED, key.c_str(), code.c_str(), modifiers,
          repeat);
      break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
      if (wid == 0)
        break;
      std::string key = keyboard::VirtualKeyToKey(wParam, lParam);
      std::string code = keyboard::VirtualKeyToCode(wParam, lParam);
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
          wid, LAUFEY_KEY_RELEASED, key.c_str(), code.c_str(), modifiers,
          false);
      break;
    }
    case WM_CLOSE: {
      bool proceed = true;
      if (wid > 0) {
        proceed =
            RuntimeLoader::GetInstance()->DispatchCloseRequestedEvent(wid);
      }
      if (!proceed) {
        // A close-requested handler deferred the close: leave the window open.
        // Not calling DestroyWindow is the standard Win32 idiom for this.
        return 0;
      }
      // Unregistration and the last-window quit check live in WM_DESTROY,
      // which every destroy path hits (this one, and CloseWindow's direct
      // DestroyWindow when a deferred close is later resolved).
      DestroyWindow(hwnd);
      return 0;
    }
    case WM_COMMAND:
      if (win32_menu::HandleMenuCommand(hwnd, wParam))
        return 0;
      break;
    case WM_DESTROY: {
      // Single exit point for window teardown: fires for WM_CLOSE-initiated
      // closes and for CloseWindow()'s direct DestroyWindow alike, so a
      // deferred close resolved via close_window still quits the message
      // loop when the last window goes away.
      std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
      if (g_hwnd_to_laufey_id.erase(hwnd) > 0 && g_hwnd_to_laufey_id.empty()) {
        PostQuitMessage(0);
      }
      return 0;
    }
    case WM_UI_TASK: {
      UiTaskData* taskData = reinterpret_cast<UiTaskData*>(lParam);
      if (taskData) {
        taskData->task(taskData->data);
        delete taskData;
      }
      return 0;
    }
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

WebView2Backend::WebView2Backend() {
  g_win_backend = this;

  // The backend is constructed on the UI thread (WinMain, before the runtime
  // thread is spawned). Remember it: all WebView2 work is marshaled here.
  ui_thread_id_ = GetCurrentThreadId();

  // Register window class
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(WNDCLASSEXW);
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = GetModuleHandle(nullptr);
  wc.lpszClassName = L"LaufeyWebView2";
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  RegisterClassExW(&wc);
  class_registered_ = true;

  // A message-only window lets RunOnUiThread deliver work to this thread even
  // before the first real window is created (the bootstrapping create_window
  // call itself is marshaled through here). It shares the class above, so its
  // WM_UI_TASK messages are handled by WindowProc.
  dispatcher_hwnd_ =
      CreateWindowExW(0, L"LaufeyWebView2", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                      nullptr, GetModuleHandle(nullptr), nullptr);
}

void WebView2Backend::RunOnUiThread(std::function<void()> task) {
  if (GetCurrentThreadId() == ui_thread_id_) {
    task();
    return;
  }
  // Heap-box the closure and a trampoline that invokes then frees it; the
  // existing WM_UI_TASK handler in WindowProc runs `task(data)` and deletes
  // the UiTaskData.
  auto* boxed = new std::function<void()>(std::move(task));
  auto* td = new UiTaskData{[](void* p) {
                              auto* fn = static_cast<std::function<void()>*>(p);
                              (*fn)();
                              delete fn;
                            },
                            boxed};
  if (!PostMessageW(dispatcher_hwnd_, WM_UI_TASK, 0,
                    reinterpret_cast<LPARAM>(td))) {
    // Posting failed (no dispatcher / queue full): don't leak, run inline as a
    // last resort even though we're off the UI thread.
    td->task(td->data);
    delete td;
  }
}

void WebView2Backend::RunOnUiThreadSync(std::function<void()> task) {
  if (GetCurrentThreadId() == ui_thread_id_) {
    task();
    return;
  }
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  RunOnUiThread([&] {
    task();
    std::lock_guard<std::mutex> lock(m);
    done = true;
    cv.notify_one();
  });
  std::unique_lock<std::mutex> lock(m);
  cv.wait(lock, [&] { return done; });
}

WebView2Backend::~WebView2Backend() {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    if (state.controller)
      state.controller->Close();
    {
      std::lock_guard<std::recursive_mutex> hlock(g_hwnd_mutex);
      g_hwnd_to_laufey_id.erase(state.hwnd);
    }
  }
  windows_.clear();
  g_win_backend = nullptr;
}

WinWindowState* WebView2Backend::GetWindow(uint32_t window_id) {
  auto it = windows_.find(window_id);
  return it != windows_.end() ? &it->second : nullptr;
}

void WebView2Backend::CreateWindow(uint32_t window_id, int width, int height) {
  CreateWindowEx(window_id, width, height, 0);
}

void WebView2Backend::CreateWindowEx(uint32_t window_id, int width, int height,
                                     uint32_t flags) {
  // Window + WebView2 creation must happen on the UI thread. This is called
  // from the runtime thread, so marshal it (the window_id is already allocated
  // by the caller, so nothing here needs to return synchronously).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, width, height, flags] {
      CreateWindowEx(window_id, width, height, flags);
    });
    return;
  }

  DWORD style = WS_OVERLAPPEDWINDOW;
  DWORD ex_style = 0;
  if (flags & LAUFEY_WINDOW_FLAG_FRAMELESS) {
    // Borderless popup: no caption / sizing frame.
    style = WS_POPUP;
  }
  if (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) {
    // Don't steal foreground/focus; keep out of the taskbar and Alt-Tab.
    ex_style |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
  }

  HWND hwnd = CreateWindowExW(
      ex_style, L"LaufeyWebView2", L"", style, CW_USEDEFAULT, CW_USEDEFAULT,
      width, height, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);

  {
    std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
    g_hwnd_to_laufey_id[hwnd] = window_id;
  }

  WinWindowState state;
  state.window_id = window_id;
  state.hwnd = hwnd;

  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    windows_[window_id] = state;
  }

  InitializeWebViewForWindow(window_id, hwnd);

  // A hidden window is created but not shown; the embedder reveals it later
  // (typically from a page-load handler) so the empty initial frame is never
  // seen. WebView2 still loads and fires NavigationCompleted while hidden.
  if (!(flags & LAUFEY_WINDOW_FLAG_HIDDEN)) {
    // Showing a non-activating panel must not take foreground from the user's
    // active window.
    ShowWindow(hwnd, (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE)
                         ? SW_SHOWNOACTIVATE
                         : SW_SHOW);
    UpdateWindow(hwnd);
  }
}

void WebView2Backend::InitializeWebViewForWindow(uint32_t window_id,
                                                 HWND hwnd) {
  // Try with the in-process "app://" custom scheme first. If registering it
  // makes environment creation fail, CreateEnvironmentForWindow retries
  // without it so the window still opens for ordinary http(s)/TCP navigations.
  CreateEnvironmentForWindow(window_id, hwnd, /*with_app_scheme=*/true);
}

void WebView2Backend::CreateEnvironmentForWindow(uint32_t window_id, HWND hwnd,
                                                 bool with_app_scheme) {
  ComPtr<ICoreWebView2EnvironmentOptions> options;
  if (with_app_scheme) {
    // Register "app" as a secure custom scheme so the in-process scheme handler
    // can serve top-level navigations to app:// like a normal origin.
    auto opts = Make<CoreWebView2EnvironmentOptions>();
    ComPtr<ICoreWebView2EnvironmentOptions4> options4;
    if (SUCCEEDED(opts.As(&options4)) && options4) {
      auto appScheme = Make<CoreWebView2CustomSchemeRegistration>(L"app");
      appScheme->put_TreatAsSecure(TRUE);
      appScheme->put_HasAuthorityComponent(TRUE);
      ICoreWebView2CustomSchemeRegistration* registrations[] = {
          appScheme.Get()};
      options4->SetCustomSchemeRegistrations(1, registrations);
    }
    options = opts;
  }

  HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, nullptr, options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, window_id, hwnd, with_app_scheme](
              HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(result) || !env) {
              if (with_app_scheme) {
                // Registering a custom scheme can make environment creation
                // fail outright — e.g. when the (shared, exe-derived) user
                // data folder was previously initialized with a different set
                // of custom schemes, WebView2 returns an error instead of
                // opening. Retry once without the scheme so the window still
                // appears; only the in-process app:// transport is lost.
                std::cerr << "WebView2 environment creation failed with the "
                             "app:// scheme (hr=0x"
                          << std::hex << result << std::dec
                          << "), retrying without it" << std::endl;
                CreateEnvironmentForWindow(window_id, hwnd,
                                           /*with_app_scheme=*/false);
                return S_OK;
              }
              std::cerr << "Failed to create WebView2 environment (hr=0x"
                        << std::hex << result << std::dec << ")" << std::endl;
              return result;
            }
            OnEnvironmentReady(window_id, hwnd, env, with_app_scheme);
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    std::cerr << "CreateCoreWebView2EnvironmentWithOptions failed to start "
                 "(hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
  }
}

void WebView2Backend::OnEnvironmentReady(uint32_t window_id, HWND hwnd,
                                         ICoreWebView2Environment* env,
                                         bool app_scheme_enabled) {
  env->CreateCoreWebView2Controller(
      hwnd,
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [this, window_id, hwnd, env, app_scheme_enabled](
              HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
            if (FAILED(result) || !controller) {
              std::cerr << "Failed to create WebView2 controller" << std::endl;
              return result;
            }

            std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
            auto* state = GetWindow(window_id);
            if (!state)
              return S_OK;

            state->controller = controller;
            controller->get_CoreWebView2(&state->webview);

            RECT bounds;
            GetClientRect(hwnd, &bounds);
            controller->put_Bounds(bounds);
            controller->put_IsVisible(TRUE);

            std::string initScript = BuildInitScript(
                RuntimeLoader::GetInstance()->GetJsNamespace(),
                "window.chrome.webview.postMessage(JSON.stringify({\n"
                "            callId: callId,\n"
                "            method: path.join('.'),\n"
                "            args: processedArgs\n"
                "          }));");
            std::wstring wInitScript(initScript.begin(), initScript.end());
            state->webview->AddScriptToExecuteOnDocumentCreated(
                wInitScript.c_str(), nullptr);

            uint32_t wid = window_id;
            state->webview->add_WebMessageReceived(
                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                    [this, wid](ICoreWebView2* sender,
                                ICoreWebView2WebMessageReceivedEventArgs* args)
                        -> HRESULT {
                      // The injected bridge script runs in every frame
                      // (AddScriptToExecuteOnDocumentCreated cannot be scoped
                      // to the main frame), so validate the message source
                      // here: only accept messages whose document URI matches
                      // the top-level document. This stops cross-origin/sub
                      // frames from invoking bindings that run with the host
                      // process's permissions.
                      LPWSTR msgSource = nullptr;
                      LPWSTR topSource = nullptr;
                      args->get_Source(&msgSource);
                      sender->get_Source(&topSource);
                      bool from_main_frame = msgSource && topSource &&
                                             wcscmp(msgSource, topSource) == 0;
                      if (msgSource) {
                        CoTaskMemFree(msgSource);
                      }
                      if (topSource) {
                        CoTaskMemFree(topSource);
                      }
                      if (!from_main_frame) {
                        return S_OK;
                      }

                      LPWSTR messageRaw;
                      args->TryGetWebMessageAsString(&messageRaw);
                      if (messageRaw) {
                        HandleJsMessage(wid, messageRaw);
                        CoTaskMemFree(messageRaw);
                      }
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // `target="_blank"` / `window.open()` request a new window, which
            // the Navigation API interceptor never sees. WebView2 would spawn a
            // popup webview; instead route http(s) destinations to the OS
            // browser and mark the request handled so no popup is created.
            state->webview->add_NewWindowRequested(
                Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                    [](ICoreWebView2* sender,
                       ICoreWebView2NewWindowRequestedEventArgs* args)
                        -> HRESULT {
                      LPWSTR uriRaw = nullptr;
                      args->get_Uri(&uriRaw);
                      if (uriRaw) {
                        if (wcsncmp(uriRaw, L"http://", 7) == 0 ||
                            wcsncmp(uriRaw, L"https://", 8) == 0) {
                          ShellExecuteW(nullptr, L"open", uriRaw, nullptr,
                                        nullptr, SW_SHOWNORMAL);
                        }
                        CoTaskMemFree(uriRaw);
                      }
                      args->put_Handled(TRUE);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // In-process app:// scheme: intercept requests and
            // bridge them to the runtime's memory transport. Only
            // wired up when the "app" scheme was actually registered
            // on the environment — otherwise an app:// filter would
            // never fire and the handler is dead weight.
            if (app_scheme_enabled) {
              ComPtr<ICoreWebView2Environment> envPtr = env;
              state->webview->AddWebResourceRequestedFilter(
                  L"app://*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
              EventRegistrationToken schemeToken;
              state->webview->add_WebResourceRequested(
                  Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                      [envPtr](ICoreWebView2* sender,
                               ICoreWebView2WebResourceRequestedEventArgs* args)
                          -> HRESULT {
                        return HandleAppResourceRequested(envPtr, args);
                      })
                      .Get(),
                  &schemeToken);
            }

            state->webview->add_ScriptDialogOpening(
                Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
                    [hwnd](ICoreWebView2* sender,
                           ICoreWebView2ScriptDialogOpeningEventArgs* args)
                        -> HRESULT {
                      COREWEBVIEW2_SCRIPT_DIALOG_KIND kind;
                      args->get_Kind(&kind);

                      LPWSTR messageRaw = nullptr;
                      args->get_Message(&messageRaw);
                      std::wstring message = messageRaw ? messageRaw : L"";
                      if (messageRaw)
                        CoTaskMemFree(messageRaw);

                      if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT) {
                        MessageBoxW(hwnd, message.c_str(), L"Alert",
                                    MB_OK | MB_ICONINFORMATION);
                        args->Accept();
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM) {
                        int result =
                            MessageBoxW(hwnd, message.c_str(), L"Confirm",
                                        MB_OKCANCEL | MB_ICONQUESTION);
                        if (result == IDOK) {
                          args->Accept();
                        }
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) {
                        // For prompt, we need a custom dialog. Use a
                        // simple approach with TaskDialog-style
                        // input. WebView2 doesn't have a built-in way
                        // to show prompt with input, so we accept
                        // with the default.
                        LPWSTR defaultTextRaw = nullptr;
                        args->get_DefaultText(&defaultTextRaw);
                        std::wstring defaultText =
                            defaultTextRaw ? defaultTextRaw : L"";
                        if (defaultTextRaw)
                          CoTaskMemFree(defaultTextRaw);

                        // Use a simple MessageBox for now — accept
                        // with default text
                        int result =
                            MessageBoxW(hwnd, message.c_str(), L"Prompt",
                                        MB_OKCANCEL | MB_ICONQUESTION);
                        if (result == IDOK) {
                          args->put_ResultText(defaultText.c_str());
                          args->Accept();
                        }
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD) {
                        args->Accept();
                      }

                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // Reveal-on-load signal: fired when a navigation finishes. Used to
            // show a window created with LAUFEY_WINDOW_FLAG_HIDDEN only once it
            // has real content, so the empty initial frame is never seen.
            state->webview->add_NavigationCompleted(
                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                    [wid](ICoreWebView2* sender,
                          ICoreWebView2NavigationCompletedEventArgs* args)
                        -> HRESULT {
                      RuntimeLoader::GetInstance()->DispatchPageLoadEvent(wid);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // Downloads: WebView2's default handling shows its in-app download
            // UI; a desktop app is expected to ask for a location with the
            // OS's own save dialog instead. DownloadStarting (ICoreWebView2_4)
            // lets us suppress the default UI, seed the dialog with WebView2's
            // suggested name and hand the chosen path back. Dismissing the
            // dialog cancels the download. On older WebView2 runtimes the
            // QueryInterface fails and the default handling stays.
            ComPtr<ICoreWebView2_4> webview4;
            if (SUCCEEDED(state->webview.As(&webview4))) {
              webview4->add_DownloadStarting(
                  Callback<ICoreWebView2DownloadStartingEventHandler>(
                      [hwnd](ICoreWebView2* sender,
                             ICoreWebView2DownloadStartingEventArgs* args)
                          -> HRESULT {
                        // ResultFilePath is pre-populated with the suggested
                        // file name in the default download folder.
                        LPWSTR defaultPath = nullptr;
                        args->get_ResultFilePath(&defaultPath);
                        // `download` matches the macOS and Linux fallbacks.
                        std::wstring suggested =
                            defaultPath ? PathFindFileNameW(defaultPath)
                                        : L"download";
                        if (defaultPath) {
                          CoTaskMemFree(defaultPath);
                        }

                        std::wstring path;
                        if (!ShowSaveDialog(hwnd, suggested, path)) {
                          // The OS dialog could not be created: fall back to
                          // WebView2's own download UI rather than dropping the
                          // download silently.
                          return S_OK;
                        }
                        args->put_Handled(TRUE);
                        if (path.empty()) {
                          args->put_Cancel(TRUE);
                        } else {
                          args->put_ResultFilePath(path.c_str());
                        }
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
            }

            state->webview_ready = true;

            if (!state->pending_url.empty()) {
              state->webview->Navigate(state->pending_url.c_str());
              state->pending_url.clear();
            }
            if (!state->pending_title.empty()) {
              SetWindowTextW(hwnd, state->pending_title.c_str());
              state->pending_title.clear();
            }

            return S_OK;
          })
          .Get());
}

void WebView2Backend::CloseWindow(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { CloseWindow(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    if (state->controller)
      state->controller->Close();
    // Deliberately not erased from g_hwnd_to_laufey_id here: WM_DESTROY
    // (sent synchronously by DestroyWindow) owns unregistration and the
    // last-window quit check, for this path and the WM_CLOSE path alike.
    DestroyWindow(state->hwnd);
    windows_.erase(window_id);
  }
}

void WebView2Backend::Navigate(uint32_t window_id, const std::string& url) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, url] { Navigate(window_id, url); });
    return;
  }
  std::wstring wurl = Utf8ToWide(url);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  if (state->webview_ready && state->webview) {
    state->webview->Navigate(wurl.c_str());
  } else {
    state->pending_url = wurl;
  }
}

void WebView2Backend::OpenExternalURL(const std::string& url) {
  std::wstring wurl = Utf8ToWide(url);
  ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

void WebView2Backend::SetTitle(uint32_t window_id, const std::string& title) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, title] { SetTitle(window_id, title); });
    return;
  }
  std::wstring wtitle = Utf8ToWide(title);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  if (state->webview_ready) {
    SetWindowTextW(state->hwnd, wtitle.c_str());
  } else {
    state->pending_title = wtitle;
  }
}

void WebView2Backend::ExecuteJs(uint32_t window_id, const std::string& script,
                                laufey_js_result_fn callback,
                                void* callback_data) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, script, callback, callback_data] {
      ExecuteJs(window_id, script, callback, callback_data);
    });
    return;
  }
  std::wstring wscript = Utf8ToWide(script);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state || !state->webview_ready || !state->webview) {
    if (callback)
      callback(nullptr, nullptr, callback_data);
    return;
  }
  if (!callback) {
    state->webview->ExecuteScript(wscript.c_str(), nullptr);
  } else {
    state->webview->ExecuteScript(
        wscript.c_str(),
        Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
            [callback, callback_data](HRESULT hr,
                                      LPCWSTR resultJson) -> HRESULT {
              if (FAILED(hr)) {
                auto errVal = laufey::Value::String("ExecuteScript failed");
                laufey_value errLaufey(errVal);
                callback(nullptr, &errLaufey, callback_data);
                return S_OK;
              }
              if (!resultJson) {
                callback(nullptr, nullptr, callback_data);
                return S_OK;
              }
              // WebView2 returns the result as a JSON string
              std::wstring wresult(resultJson);
              std::string result(wresult.begin(), wresult.end());
              auto val = json::ParseJson(result);
              laufey_value laufey(val);
              callback(&laufey, nullptr, callback_data);
              return S_OK;
            })
            .Get());
  }
}

void WebView2Backend::Quit() {
  PostQuitMessage(0);
}

// Window-state mutators run on the UI thread. Win32 setters like SetWindowPos
// and ShowWindow deliver messages (WM_SIZE, WM_SHOWWINDOW, ...) to the owning
// thread SYNCHRONOUSLY, and WindowProc's handlers take windows_mutex_ -- so
// calling them from another thread while holding that mutex deadlocks: the
// caller waits for the UI thread to process the sent message, the UI thread
// waits for the caller's mutex. On the UI thread the recursive_mutex makes the
// WindowProc re-entry safe.
void WebView2Backend::SetWindowSize(uint32_t window_id, int width, int height) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, width, height] {
      SetWindowSize(window_id, width, height);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    SetWindowPos(state->hwnd, nullptr, 0, 0, width, height,
                 SWP_NOMOVE | SWP_NOZORDER);
  }
}

void WebView2Backend::GetWindowSize(uint32_t window_id, int* width,
                                    int* height) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    RECT rect;
    if (GetWindowRect(state->hwnd, &rect)) {
      if (width)
        *width = rect.right - rect.left;
      if (height)
        *height = rect.bottom - rect.top;
    }
  }
}

void WebView2Backend::SetWindowPosition(uint32_t window_id, int x, int y) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, x, y] { SetWindowPosition(window_id, x, y); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    SetWindowPos(state->hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
  }
}

void WebView2Backend::GetWindowPosition(uint32_t window_id, int* x, int* y) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    RECT rect;
    if (GetWindowRect(state->hwnd, &rect)) {
      if (x)
        *x = rect.left;
      if (y)
        *y = rect.top;
    }
  }
}

void WebView2Backend::SetResizable(uint32_t window_id, bool resizable) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, resizable] { SetResizable(window_id, resizable); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    LONG style = GetWindowLong(state->hwnd, GWL_STYLE);
    if (resizable) {
      style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
    } else {
      style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    }
    SetWindowLong(state->hwnd, GWL_STYLE, style);
  }
}

bool WebView2Backend::IsResizable(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? (GetWindowLong(state->hwnd, GWL_STYLE) & WS_THICKFRAME) != 0
               : false;
}

void WebView2Backend::SetAlwaysOnTop(uint32_t window_id, bool always_on_top) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, always_on_top] {
      SetAlwaysOnTop(window_id, always_on_top);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    SetWindowPos(state->hwnd, always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
                 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
  }
}

bool WebView2Backend::IsAlwaysOnTop(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? (GetWindowLong(state->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0
               : false;
}

void WebView2Backend::SetWindowOpacity(uint32_t window_id, double opacity) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, opacity] { SetWindowOpacity(window_id, opacity); });
    return;
  }
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  LONG ex = GetWindowLong(state->hwnd, GWL_EXSTYLE);
  if (opacity >= 1.0) {
    // Fully opaque: drop the layered style so the window renders on the normal
    // (non-redirected) path with no per-window alpha overhead. Exception:
    // click passthrough (WS_EX_TRANSPARENT) only works on a layered window,
    // so keep the style and just reset the alpha while it's active.
    if (ex & WS_EX_LAYERED) {
      if (ex & WS_EX_TRANSPARENT) {
        SetLayeredWindowAttributes(state->hwnd, 0, 255, LWA_ALPHA);
      } else {
        SetWindowLong(state->hwnd, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        RedrawWindow(state->hwnd, nullptr, nullptr,
                     RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
      }
    }
    return;
  }
  if (!(ex & WS_EX_LAYERED)) {
    SetWindowLong(state->hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
  }
  SetLayeredWindowAttributes(state->hwnd, 0, (BYTE)(opacity * 255.0 + 0.5),
                             LWA_ALPHA);
}

double WebView2Backend::GetWindowOpacity(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return 1.0;
  if (!(GetWindowLong(state->hwnd, GWL_EXSTYLE) & WS_EX_LAYERED))
    return 1.0;
  BYTE alpha = 255;
  DWORD flags = 0;
  if (GetLayeredWindowAttributes(state->hwnd, nullptr, &alpha, &flags) &&
      (flags & LWA_ALPHA)) {
    return alpha / 255.0;
  }
  return 1.0;
}

void WebView2Backend::SetClickPassthrough(uint32_t window_id, bool enabled) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, enabled] {
      SetClickPassthrough(window_id, enabled);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  LONG ex = GetWindowLong(state->hwnd, GWL_EXSTYLE);
  if (enabled) {
    // WS_EX_TRANSPARENT excludes the whole top-level window (children
    // included, so also the WebView2 host) from mouse hit-testing, but only
    // takes effect on a layered window.
    bool newly_layered = !(ex & WS_EX_LAYERED);
    SetWindowLong(state->hwnd, GWL_EXSTYLE,
                  ex | WS_EX_TRANSPARENT | WS_EX_LAYERED);
    if (newly_layered) {
      // A window that just became layered renders nothing until its
      // transparency attributes are set; fully opaque keeps it visually
      // unchanged.
      SetLayeredWindowAttributes(state->hwnd, 0, 255, LWA_ALPHA);
    }
  } else {
    LONG new_ex = ex & ~WS_EX_TRANSPARENT;
    // Drop the layered style too unless a window opacity < 1.0 still needs it.
    BYTE alpha = 255;
    DWORD flags = 0;
    bool has_alpha =
        (ex & WS_EX_LAYERED) &&
        GetLayeredWindowAttributes(state->hwnd, nullptr, &alpha, &flags) &&
        (flags & LWA_ALPHA) && alpha < 255;
    if (!has_alpha)
      new_ex &= ~WS_EX_LAYERED;
    if (new_ex != ex) {
      SetWindowLong(state->hwnd, GWL_EXSTYLE, new_ex);
      if ((ex & WS_EX_LAYERED) && !(new_ex & WS_EX_LAYERED)) {
        RedrawWindow(state->hwnd, nullptr, nullptr,
                     RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
      }
    }
  }
}

bool WebView2Backend::IsClickPassthrough(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? (GetWindowLong(state->hwnd, GWL_EXSTYLE) &
                  WS_EX_TRANSPARENT) != 0
               : false;
}

bool WebView2Backend::IsVisible(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? IsWindowVisible(state->hwnd) != FALSE : false;
}

void WebView2Backend::Show(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Show(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    ShowWindow(state->hwnd, SW_SHOW);
}

void WebView2Backend::Hide(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Hide(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    ShowWindow(state->hwnd, SW_HIDE);
}

void WebView2Backend::Focus(uint32_t window_id) {
  // Also needs the UI thread for correctness, not just deadlock avoidance:
  // SetFocus only works on windows owned by the calling thread.
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Focus(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    ShowWindow(state->hwnd, SW_SHOW);
    SetForegroundWindow(state->hwnd);
    SetFocus(state->hwnd);
  }
}

void WebView2Backend::PostUiTask(void (*task)(void*), void* data) {
  // Always deliverable: the message-only dispatcher window exists from
  // construction, so this works even before the first real window is created
  // (the old "post to the first window" path silently dropped the task then).
  PostMessageW(dispatcher_hwnd_, WM_UI_TASK, 0,
               reinterpret_cast<LPARAM>(new UiTaskData{task, data}));
}

void WebView2Backend::InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                                       laufey::ValuePtr args) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback_id, args] {
      InvokeJsCallback(window_id, callback_id, args);
    });
    return;
  }
  std::string argsJson = json::Serialize(args);
  std::wstring wscript =
      Utf8ToWide(BuildInvokeCallbackScript(callback_id, argsJson));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  if (window_id == 0) {
    for (auto& [wid, state] : windows_) {
      if (state.webview_ready && state.webview) {
        state.webview->ExecuteScript(wscript.c_str(), nullptr);
      }
    }
  } else {
    auto* state = GetWindow(window_id);
    if (state && state->webview_ready && state->webview) {
      state->webview->ExecuteScript(wscript.c_str(), nullptr);
    }
  }
}

void WebView2Backend::ReleaseJsCallback(uint32_t window_id,
                                        uint64_t callback_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback_id] {
      ReleaseJsCallback(window_id, callback_id);
    });
    return;
  }
  std::wstring wscript = Utf8ToWide(BuildReleaseCallbackScript(callback_id));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  if (window_id == 0) {
    for (auto& [wid, state] : windows_) {
      if (state.webview_ready && state.webview) {
        state.webview->ExecuteScript(wscript.c_str(), nullptr);
      }
    }
  } else {
    auto* state = GetWindow(window_id);
    if (state && state->webview_ready && state->webview) {
      state->webview->ExecuteScript(wscript.c_str(), nullptr);
    }
  }
}

void WebView2Backend::RespondToJsCall(uint32_t window_id, uint64_t call_id,
                                      laufey::ValuePtr result,
                                      laufey::ValuePtr error) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, call_id, result, error] {
      RespondToJsCall(window_id, call_id, result, error);
    });
    return;
  }
  std::string resultJson = json::Serialize(result);
  std::string errorJson = error ? json::Serialize(error) : "null";
  std::wstring wscript = Utf8ToWide(BuildRespondScript(
      call_id, resultJson, errorJson, static_cast<bool>(error)));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state && state->webview_ready && state->webview) {
    state->webview->ExecuteScript(wscript.c_str(), nullptr);
  }
}

void WebView2Backend::Run() {
  MSG msg;
  while (GetMessage(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }
}

void WebView2Backend::HandleJsMessage(uint32_t window_id,
                                      const std::wstring& json) {
  std::string jsonStr = WideToUtf8(json);
  laufey::ValuePtr msg = json::ParseJson(jsonStr);
  if (!msg || !msg->IsDict())
    return;

  const auto& dict = msg->GetDict();

  auto callIdIt = dict.find("callId");
  auto methodIt = dict.find("method");
  auto argsIt = dict.find("args");

  if (callIdIt == dict.end() || methodIt == dict.end())
    return;

  uint64_t call_id = 0;
  if (callIdIt->second->IsInt()) {
    call_id = static_cast<uint64_t>(callIdIt->second->GetInt());
  } else if (callIdIt->second->IsDouble()) {
    call_id = static_cast<uint64_t>(callIdIt->second->GetDouble());
  }

  std::string method =
      methodIt->second->IsString() ? methodIt->second->GetString() : "";
  laufey::ValuePtr args =
      (argsIt != dict.end()) ? argsIt->second : laufey::Value::List();

  RuntimeLoader::GetInstance()->OnJsCall(window_id, call_id, method, args);
}

// ============================================================================
// Application Menu
// ============================================================================

void WebView2Backend::SetApplicationMenu(uint32_t window_id,
                                         laufey_value_t* menu_template,
                                         const laufey_backend_api_t* api,
                                         laufey_menu_click_fn on_click,
                                         void* on_click_data) {
  if (!menu_template)
    return;
  // SetMenu/DrawMenuBar message the window's owning (UI) thread synchronously
  // (deadlock if called here while holding windows_mutex_ — see the
  // window-state mutators above). Marshal SYNCHRONOUSLY because
  // `menu_template` is caller-owned and only guaranteed to outlive this call.
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->hwnd) {
      win32_menu::SetApplicationMenu(state->hwnd, menu_template, api, on_click,
                                     on_click_data, window_id);
    }
  });
}

// ============================================================================
// Context Menu
// ============================================================================

void WebView2Backend::ShowContextMenu(uint32_t window_id, int x, int y,
                                      laufey_value_t* menu_template,
                                      const laufey_backend_api_t* api,
                                      laufey_menu_click_fn on_click,
                                      void* on_click_data) {
  if (!menu_template)
    return;
  // TrackPopupMenu only works on the window's owning (UI) thread, and the
  // call was already blocking (the popup runs a modal loop). Marshal
  // SYNCHRONOUSLY: `menu_template` is caller-owned and only guaranteed to
  // outlive this call.
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->hwnd) {
      win32_menu::ShowContextMenu(state->hwnd, x, y, menu_template, api,
                                  on_click, on_click_data, window_id);
    }
  });
}

// ============================================================================
// DevTools
// ============================================================================

void WebView2Backend::OpenDevTools(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { OpenDevTools(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state && state->webview) {
    state->webview->OpenDevToolsWindow();
  }
}

void WebView2Backend::PrintToPdf(uint32_t window_id,
                                 laufey_pdf_result_fn callback,
                                 void* callback_data) {
  if (!callback)
    return;
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback, callback_data] {
      PrintToPdf(window_id, callback, callback_data);
    });
    return;
  }
  ComPtr<ICoreWebView2> webview;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview_ready || !state->webview) {
      callback(nullptr, 0, "window not found", callback_data);
      return;
    }
    webview = state->webview;
  }
  ComPtr<ICoreWebView2_16> webview16;
  if (FAILED(webview.As(&webview16)) || !webview16) {
    callback(nullptr, 0,
             "print_to_pdf requires a newer WebView2 runtime "
             "(ICoreWebView2_16)",
             callback_data);
    return;
  }
  HRESULT hr = webview16->PrintToPdfStream(
      nullptr,
      Callback<ICoreWebView2PrintToPdfStreamCompletedHandler>(
          [callback, callback_data](HRESULT errorCode,
                                    IStream* pdfStream) -> HRESULT {
            if (FAILED(errorCode) || !pdfStream) {
              callback(nullptr, 0, "failed to create PDF", callback_data);
              return S_OK;
            }
            std::vector<uint8_t> buffer;
            uint8_t chunk[65536];
            ULONG bytesRead = 0;
            for (;;) {
              HRESULT rhr = pdfStream->Read(chunk, sizeof(chunk), &bytesRead);
              if (FAILED(rhr)) {
                callback(nullptr, 0, "failed to read PDF stream",
                         callback_data);
                return S_OK;
              }
              if (bytesRead == 0)
                break;
              buffer.insert(buffer.end(), chunk, chunk + bytesRead);
            }
            callback(buffer.empty() ? nullptr : buffer.data(), buffer.size(),
                     nullptr, callback_data);
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    callback(nullptr, 0, "failed to start PDF print", callback_data);
  }
}

// ============================================================================
// Dialog
// ============================================================================

int WebView2Backend::ShowDialog(uint32_t /*window_id*/, int dialog_type,
                                const std::string& title,
                                const std::string& message,
                                const std::string& default_value,
                                char** out_input_value) {
  return laufey_common::ShowDialogWin(dialog_type, title, message,
                                      default_value, out_input_value);
}

// ============================================================================
// Dock / taskbar (Windows)
// ============================================================================

void WebView2Backend::BounceDock(int type) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    if (!state.hwnd)
      continue;
    FLASHWINFO fi = {sizeof(FLASHWINFO), state.hwnd, 0, 0, 0};
    if (type == LAUFEY_DOCK_BOUNCE_CRITICAL) {
      fi.dwFlags = FLASHW_ALL | FLASHW_TIMER;
      fi.uCount = 0;
    } else {
      fi.dwFlags = FLASHW_TIMERNOFG;
      fi.uCount = 3;
    }
    FlashWindowEx(&fi);
  }
}

// Badge via title prefix. Saved-titles map lives in
// laufey_common::ApplyTitlePrefixBadge. Win32 titles are UTF-16 natively
// but ApplyTitlePrefixBadge works in UTF-8 — we round-trip through
// Utf8ToWide / WideToUtf8 here.
void WebView2Backend::SetDockBadge(const char* badge_or_null) {
  std::string badge =
      (badge_or_null && *badge_or_null) ? std::string(badge_or_null) : "";
  // GetWindowTextW/SetWindowTextW send WM_GETTEXT/WM_SETTEXT to the owning
  // (UI) thread synchronously; marshal like the window-state mutators above.
  // An empty badge means "clear", so re-passing badge.c_str() is lossless.
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, badge] { SetDockBadge(badge.c_str()); });
    return;
  }
  std::lock_guard<std::recursive_mutex> wlock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    if (!state.hwnd)
      continue;
    wchar_t buf[512];
    int n = GetWindowTextW(state.hwnd, buf, 512);
    std::wstring current_w(buf, n);
    // UTF-16 → UTF-8 for ApplyTitlePrefixBadge.
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, current_w.c_str(), n,
                                       nullptr, 0, nullptr, nullptr);
    std::string current_u8(utf8_len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, current_w.c_str(), n, current_u8.data(),
                        utf8_len, nullptr, nullptr);
    std::string next_u8 =
        laufey_common::ApplyTitlePrefixBadge(wid, current_u8, badge);
    std::wstring next_w = Utf8ToWide(next_u8);
    SetWindowTextW(state.hwnd, next_w.c_str());
  }
}

// ============================================================================
// Tray / status bar (Windows)
// ============================================================================
//
// Thin trampolines over backend-common/src/tray_win.cc.

uint32_t WebView2Backend::CreateTrayIcon() {
  uint32_t tray_id = laufey_common::CreateTrayIconWin();
  laufey_common::FinalizeTrayIconWin(tray_id);
  return tray_id;
}
void WebView2Backend::DestroyTrayIcon(uint32_t tray_id) {
  laufey_common::DestroyTrayIconWin(tray_id);
}
void WebView2Backend::SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                                  size_t len) {
  laufey_common::SetTrayIconWin(tray_id, png_bytes, len);
}
void WebView2Backend::SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                                      size_t len) {
  laufey_common::SetTrayIconDarkWin(tray_id, png_bytes, len);
}

bool WebView2Backend::GetTrayIconBounds(uint32_t tray_id, int* x, int* y,
                                        int* width, int* height) {
  return laufey_common::GetTrayIconBoundsWin(tray_id, x, y, width, height);
}
void WebView2Backend::SetTrayDoubleClickHandler(uint32_t tray_id,
                                                laufey_tray_click_fn handler,
                                                void* user_data) {
  laufey_common::SetTrayDoubleClickHandlerWin(tray_id, handler, user_data);
}
void WebView2Backend::SetTrayTooltip(uint32_t tray_id,
                                     const char* tooltip_or_null) {
  laufey_common::SetTrayTooltipWin(tray_id, tooltip_or_null);
}
void WebView2Backend::SetTrayMenu(uint32_t tray_id,
                                  laufey_value_t* menu_template,
                                  const laufey_backend_api_t* api,
                                  laufey_menu_click_fn on_click,
                                  void* on_click_data) {
  laufey_common::SetTrayMenuWin(tray_id, menu_template, api, on_click,
                                on_click_data);
}
void WebView2Backend::SetTrayClickHandler(uint32_t tray_id,
                                          laufey_tray_click_fn handler,
                                          void* user_data) {
  laufey_common::SetTrayClickHandlerWin(tray_id, handler, user_data);
}
// ============================================================================
// Notifications (WebView2 Windows)
// ============================================================================
//
// Thin trampoline over backend-common/src/notifications_win.cc.

uint32_t WebView2Backend::ShowNotification(
    laufey_value_t* options, const laufey_backend_api_t* api,
    laufey_notification_event_fn on_event, void* user_data) {
  laufey_common::NotificationOptions opts =
      laufey_common::ParseNotificationOptions(options, api);
  return laufey_common::ShowNotificationWin(opts, on_event, user_data);
}

void WebView2Backend::CloseNotification(uint32_t notification_id) {
  laufey_common::CloseNotificationWin(notification_id);
}

// ============================================================================
// Factory Function
// ============================================================================

LaufeyBackend* CreateLaufeyBackend() {
  return new WebView2Backend();
}
