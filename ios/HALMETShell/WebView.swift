import SwiftUI
import WebKit

// Holds the web UI URL + a handle on the WKWebView so the settings sheet can
// (re)load a different URL without recreating the web view.
@MainActor
final class WebController: ObservableObject {
    @Published var url: URL
    weak var webView: WKWebView?

    init() {
        url = URL(string: SettingsStore.shared.webURLString)
            ?? URL(string: SettingsStore.defaultURLString)!
    }

    func load() {
        webView?.load(URLRequest(url: url))
    }
}

// Thin remote shell: the HALMET web UI is loaded from SettingsStore's URL
// (GitHub Pages deploy, or the https dev proxy while iterating). Feature
// updates ship through web hosting - this view only changes when the bridge
// surface changes.
//
// The navigator.bluetooth polyfill is injected at document start, gated on
// the native message handler existing (see the polyfill's own guard) - so in
// any non-shell context the real/bluetooth situation is untouched.
struct WebView: UIViewRepresentable {
    @ObservedObject var bleManager: BleManager
    @ObservedObject var web: WebController

    func makeCoordinator() -> Coordinator {
        Coordinator(bleManager: bleManager)
    }

    func makeUIView(context: Context) -> WKWebView {
        let configuration = WKWebViewConfiguration()
        let controller = configuration.userContentController
        controller.add(context.coordinator.bridge, name: "halmetBluetooth")

        if let polyfillURL = Bundle.main.url(
            forResource: "web_bluetooth_polyfill",
            withExtension: "js",
        ),
            let polyfillSource = try? String(contentsOf: polyfillURL, encoding: .utf8) {
            let script = WKUserScript(
                source: polyfillSource,
                injectionTime: .atDocumentStart,
                forMainFrameOnly: true,
            )
            controller.addUserScript(script)
        }

        let webView = WKWebView(frame: .zero, configuration: configuration)
        if #available(iOS 16.4, *) {
            webView.isInspectable = true
        }
        context.coordinator.bridge.attach(webView: webView)
        web.webView = webView
        webView.load(URLRequest(url: web.url))

        return webView
    }

    func updateUIView(_ uiView: WKWebView, context: Context) {}

    @MainActor
    final class Coordinator {
        let bridge: BluetoothBridge

        init(bleManager: BleManager) {
            bridge = BluetoothBridge(bleManager: bleManager)
        }
    }
}
