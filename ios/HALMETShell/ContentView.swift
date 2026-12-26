import SwiftUI

struct ContentView: View {
    @StateObject private var bleManager = BleManager()
    @StateObject private var web = WebController()
    @State private var showSettings = false

    var body: some View {
        ZStack(alignment: .topTrailing) {
            WebView(bleManager: bleManager, web: web)
                .ignoresSafeArea(edges: .bottom)

            // Floating gear: the only native chrome. Everything else is the
            // remote web UI.
            Button {
                showSettings = true
            } label: {
                Image(systemName: "gearshape.fill")
                    .font(.system(size: 14, weight: .semibold))
                    .padding(9)
                    .background(.ultraThinMaterial, in: Circle())
            }
            .padding(.trailing, 14)
            .padding(.top, 4)
            .accessibilityLabel("Settings")
        }
        .sheet(isPresented: $bleManager.showDevicePicker) {
            DevicePickerView(bleManager: bleManager)
        }
        .sheet(isPresented: $showSettings) {
            SettingsView(bleManager: bleManager, web: web)
        }
    }
}

private struct SettingsView: View {
    @ObservedObject var bleManager: BleManager
    @ObservedObject var web: WebController
    @Environment(\.dismiss) private var dismiss
    @State private var urlString: String = ""

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("Web UI URL", text: $urlString)
                        .textInputAutocapitalization(.never)
                        .keyboardType(.URL)
                        .autocorrectionDisabled()
                } header: {
                    Text("Web UI")
                } footer: {
                    Text("The HALMET interface is loaded from this URL - updates ship through web hosting, the app itself stays as it is. Must be https://. Point it at your dev proxy (\u{2026}/halmet/) while iterating, or the GitHub Pages URL for the shipped build.")
                }

                Section("Bluetooth") {
                    if let name = bleManager.connectedDeviceName {
                        Label("Connected: \(name)", systemImage: "checkmark.circle.fill")
                            .foregroundStyle(.green)
                    } else {
                        Label("Not connected", systemImage: "circle")
                            .foregroundStyle(.secondary)
                    }
                }
            }
            .navigationTitle("HALMET Settings")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Save & Reload") {
                        let trimmed = urlString.trimmingCharacters(in: .whitespacesAndNewlines)
                        if !trimmed.isEmpty {
                            SettingsStore.shared.webURLString = trimmed
                        }
                        if let url = URL(string: SettingsStore.shared.webURLString) {
                            web.url = url
                        }
                        web.load()
                        dismiss()
                    }
                }
            }
            .onAppear {
                urlString = web.url.absoluteString
            }
        }
    }
}

#Preview {
    ContentView()
}
