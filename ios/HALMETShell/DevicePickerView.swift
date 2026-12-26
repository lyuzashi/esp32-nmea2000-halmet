import SwiftUI

// Native chooser for requestDevice() - the WKWebView equivalent of the
// browser's device picker. (Adapted from joshmcarthur/yhk-mini-printer,
// MIT License.)
struct DevicePickerView: View {
    @ObservedObject var bleManager: BleManager
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            Group {
                if bleManager.discoveredDevices.isEmpty {
                    VStack(spacing: 12) {
                        Image(systemName: "dot.radiowaves.left.and.right")
                            .font(.largeTitle)
                        Text("Searching")
                            .font(.headline)
                        Text("Power your NAVLink Blue board and keep it nearby.")
                            .font(.subheadline)
                            .foregroundStyle(.secondary)
                            .multilineTextAlignment(.center)
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .padding()
                } else {
                    List(bleManager.discoveredDevices) { device in
                        Button {
                            bleManager.selectDevice(device)
                            dismiss()
                        } label: {
                            VStack(alignment: .leading, spacing: 4) {
                                Text(device.name)
                                    .font(.headline)
                                Text(device.id)
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                }
            }
            .navigationTitle("Select Device")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") {
                        bleManager.cancelDevicePicker()
                        dismiss()
                    }
                }
            }
        }
    }
}
