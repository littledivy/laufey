# Downloads

Pages in a laufey webview can download files the same way they would in a
browser: clicking an `<a download>` link, navigating to a response with
`Content-Disposition: attachment`, or saving a `Blob` the page created (a
generated CSV, an export, an image). A webview has no download UI of its own, so
the host is responsible for deciding where the bytes go. laufey asks the user
with the operating system's own "Save As" dialog:

```html
<button id="export">Export report</button>
<script>
document.getElementById("export").addEventListener("click", () => {
  const blob = new Blob(["report contents"], { type: "text/plain" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = "report.txt";
  a.click();
  URL.revokeObjectURL(url);
});
</script>
```

The dialog is seeded with the file name the page (or the server's
`Content-Disposition` header) suggests, or `download` when neither suggests one.
Dismissing it cancels the download — nothing is written. The browser engine
streams the bytes to the chosen path itself, so file contents never pass through
the runtime.

Every page-triggered download asks; there is no per-app configuration of the
save flow yet, and no callback for download progress or failures: a failed write
(a full disk, a path the app cannot write) stops the download without telling
the app.

The dialog is the platform's standard save panel on macOS, Windows and Linux:

| Platform | Dialog                 |
| -------- | ---------------------- |
| macOS    | `NSSavePanel`          |
| Windows  | `IFileSaveDialog`      |
| Linux    | `GtkFileChooserNative` |

- **macOS**: needs macOS 11.3 or newer; on older systems page downloads are not
  started.
- **Windows**: needs a WebView2 runtime with `ICoreWebView2_4`. If the runtime
  lacks it, or the dialog cannot be opened, WebView2's own in-app download UI is
  used instead, and saves to the default folder.
- **Linux**: inside a sandbox (Flatpak) the chooser goes through the XDG desktop
  portal; otherwise GTK's own chooser is used.

The CEF backend uses CEF's native "Save As" dialog, which starts in the system
temp directory. The Winit backend has no web engine and never downloads
anything. The iOS backend (WKWebView) does not handle downloads yet.
