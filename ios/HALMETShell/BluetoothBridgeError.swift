import Foundation

// Errors cross the bridge as DOMException(name, message) so the web UI sees
// Web Bluetooth-style failures. (Adapted from joshmcarthur/yhk-mini-printer,
// MIT License; extended with service/payload cases for the HALMET surface.)
enum BluetoothBridgeError: LocalizedError {
    case notFound(String)
    case securityError(String)
    case notConnected
    case serviceNotFound(String)
    case characteristicNotFound(String)
    case invalidDeviceId
    case invalidPayload
    case bluetoothUnavailable(String)

    var errorDescription: String? {
        switch self {
        case .notFound(let message):
            return message
        case .securityError(let message):
            return message
        case .notConnected:
            return "The board is not connected."
        case .serviceNotFound(let message):
            return message
        case .characteristicNotFound(let message):
            return message
        case .invalidDeviceId:
            return "Invalid device identifier."
        case .invalidPayload:
            return "Invalid payload (expected base64)."
        case .bluetoothUnavailable(let message):
            return message
        }
    }

    var domExceptionName: String {
        switch self {
        case .notFound, .serviceNotFound, .characteristicNotFound:
            return "NotFoundError"
        case .securityError, .bluetoothUnavailable:
            return "SecurityError"
        case .invalidPayload:
            return "TypeError"
        case .notConnected, .invalidDeviceId:
            return "NetworkError"
        }
    }
}
