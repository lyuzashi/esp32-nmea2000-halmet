import Foundation
import WebKit

// Web Bluetooth bridge: parses JSON messages from the injected polyfill,
// dispatches them to BleManager, and resolves/rejects the JS promises. Also
// forwards native events (notification values, disconnects) back to the page.
// (Skeleton from joshmcarthur/yhk-mini-printer, MIT License; extended for the
// full HALMET GATT surface - see BleManager.swift.)
@MainActor
final class BluetoothBridge: NSObject, WKScriptMessageHandler {
    private weak var webView: WKWebView?
    private let bleManager: BleManager

    init(bleManager: BleManager) {
        self.bleManager = bleManager
        super.init()
        bleManager.eventSink = { [weak self] event in
            self?.emitToWeb(event)
        }
    }

    func attach(webView: WKWebView) {
        self.webView = webView
    }

    // MARK: - WKScriptMessageHandler

    func userContentController(
        _ userContentController: WKUserContentController,
        didReceive message: WKScriptMessage,
    ) {
        guard message.name == "halmetBluetooth",
              let body = message.body as? [String: Any],
              let requestId = body["id"] as? Int,
              let method = body["method"] as? String else {
            return
        }

        let args = body["args"] as? [String: Any] ?? [:]

        Task {
            do {
                let result = try await handle(method: method, args: args)
                resolve(requestId: requestId, result: result)
            } catch {
                reject(requestId: requestId, error: error)
            }
        }
    }

    // MARK: - dispatch

    private func handle(method: String, args: [String: Any]) async throws -> [String: Any]? {
        switch method {
        case "requestDevice":
            let options = args["options"] as? [String: Any]
            let device = try await bleManager.requestDevice(options: options)
            return ["deviceId": device.id, "name": device.name]

        case "getConnectionState":
            if let connection = bleManager.connectionState() {
                return ["connected": true, "deviceId": connection.id, "name": connection.name]
            }
            return ["connected": false]

        case "gattConnect":
            let deviceId = try requiredString(args, key: "deviceId")
            try await bleManager.connect(deviceId: deviceId)
            return nil

        case "gattDisconnect":
            let deviceId = try requiredString(args, key: "deviceId")
            bleManager.disconnect(deviceId: deviceId)
            return nil

        case "getPrimaryService":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            try bleManager.getPrimaryService(deviceId: deviceId, serviceUuid: serviceUuid)
            return nil

        case "getCharacteristic":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            try bleManager.getCharacteristic(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
            return nil

        case "startNotifications":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            try bleManager.startNotifications(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
            return nil

        case "stopNotifications":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            try bleManager.stopNotifications(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
            return nil

        case "readValue":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            let data = try await bleManager.readValue(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
            return ["data": data.base64EncodedString()]

        case "writeValueWithResponse":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            let data = try base64Data(args)
            try await bleManager.writeValue(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid,
                data: data, withResponse: true)
            return nil

        case "writeValueWithoutResponse":
            let deviceId = try requiredString(args, key: "deviceId")
            let serviceUuid = try requiredString(args, key: "serviceUuid")
            let characteristicUuid = try requiredString(args, key: "characteristicUuid")
            let data = try base64Data(args)
            try await bleManager.writeValue(
                deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid,
                data: data, withResponse: false)
            return nil

        default:
            throw BluetoothBridgeError.bluetoothUnavailable(
                "Unsupported Bluetooth method: \(method)")
        }
    }

    private func requiredString(_ args: [String: Any], key: String) throws -> String {
        guard let value = args[key] as? String, !value.isEmpty else {
            throw BluetoothBridgeError.invalidDeviceId
        }
        return value
    }

    private func base64Data(_ args: [String: Any]) throws -> Data {
        let encoded = try requiredString(args, key: "data")
        guard let data = Data(base64Encoded: encoded) else {
            throw BluetoothBridgeError.invalidPayload
        }
        return data
    }

    // MARK: - JS callbacks
    //
    // Payloads go through JSONSerialization (never hand-escaped strings):
    // the result is a valid JS object literal, so quoting/escaping is exact.

    private func resolve(requestId: Int, result: [String: Any]?) {
        guard let webView else {
            return
        }
        webView.evaluateJavaScript("window.__halmetBle.resolve(\(requestId), \(jsLiteral(result)))")
    }

    private func reject(requestId: Int, error: Error) {
        guard let webView else {
            return
        }
        let bridgeError = error as? BluetoothBridgeError
        let payload: [String: Any] = [
            "name": bridgeError?.domExceptionName ?? "Error",
            "message": error.localizedDescription,
        ]
        webView.evaluateJavaScript("window.__halmetBle.reject(\(requestId), \(jsLiteral(payload)))")
    }

    private func emitToWeb(_ event: [String: Any]) {
        guard let webView else {
            return
        }
        webView.evaluateJavaScript("window.__halmetBle.event(\(jsLiteral(event)))")
    }

    private func jsLiteral(_ object: [String: Any]?) -> String {
        guard let object,
              let data = try? JSONSerialization.data(withJSONObject: object),
              let json = String(data: data, encoding: .utf8) else {
            return "null"
        }
        return json
    }
}
