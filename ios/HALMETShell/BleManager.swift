import CoreBluetooth
import Foundation

// Generic Web Bluetooth bridge for HALMET (architecture adapted from
// joshmcarthur/yhk-mini-printer, MIT License).
//
// The printer original hardcodes one service + two characteristics and
// fire-and-forgets notifications. This manager implements the GATT surface
// the HALMET web UI actually uses (lib/halmetWeb/web/ble-transport.js):
//
//   - two services (halmet API + NAVLink stream), four characteristics,
//     three notification streams
//   - real service/characteristic discovery that THROWS when something is
//     missing - the UI wraps optional services in try/catch and depends on it
//   - connect() resolves only after full GATT discovery, closing the race
//     the UI's reattachOta() works around on real Web Bluetooth
//   - read, write-with-response and write-without-response, chunked to the
//     iOS maximum write length (OTA payloads)
//   - notification values and disconnects forwarded to the page as events;
//     the JS polyfill turns them into characteristicvaluechanged /
//     gattserverdisconnected
//
// One connected peripheral at a time - the web UI holds a single connection.
@MainActor
final class BleManager: NSObject, ObservableObject {
    @Published private(set) var discoveredDevices: [DiscoveredDevice] = []
    @Published var showDevicePicker = false
    @Published private(set) var isScanning = false
    @Published private(set) var connectedDeviceName: String?

    /// Set by BluetoothBridge; forwards native events to the web page.
    var eventSink: (([String: Any]) -> Void)?

    private var centralManager: CBCentralManager!

    // --- requestDevice chooser ---
    private var pickerContinuation: CheckedContinuation<(id: String, name: String), Error>?
    private struct ScanFilter {
        var services: Set<String> = []    // lowercased canonical 128-bit UUIDs
        var namePrefix: String = ""       // lowercased
    }
    private var scanFilters: [ScanFilter] = []
    private var scanAcceptAll = false

    // --- GATT state ---
    private var peripheralsById: [String: CBPeripheral] = [:]
    private var connectedPeripheral: CBPeripheral?
    private var connectContinuation: CheckedContinuation<Void, Error>?
    private var serviceDiscoverContinuation: CheckedContinuation<Void, Error>?
    private var pendingCharacteristicDiscovery = 0
    private var writeContinuation: CheckedContinuation<Void, Error>?
    private var readContinuation: CheckedContinuation<Data, Error>?

    override init() {
        super.init()
        centralManager = CBCentralManager(delegate: self, queue: nil)
    }

    // MARK: - requestDevice (the web UI's Connect button)

    func requestDevice(options: [String: Any]?) async throws -> (id: String, name: String) {
        // Already connected? Real Web Bluetooth would show the chooser again,
        // but an idempotent "return the live connection" makes the Connect
        // button harmless after a page reload and skips a pointless scan.
        if let peripheral = connectedPeripheral, peripheral.state == .connected {
            return (peripheral.identifier.uuidString,
                    connectedDeviceName ?? peripheral.name ?? "BLE Device")
        }

        try await ensurePoweredOn()
        discoveredDevices.removeAll()
        parseFilters(options)

        return try await withCheckedThrowingContinuation { continuation in
            pickerContinuation = continuation
            showDevicePicker = true
            startScanning()
        }
    }

    func selectDevice(_ device: DiscoveredDevice) {
        stopScanning()
        showDevicePicker = false
        peripheralsById[device.id] = device.peripheral
        connectedDeviceName = device.name
        pickerContinuation?.resume(returning: (device.id, device.name))
        pickerContinuation = nil
    }

    func cancelDevicePicker() {
        stopScanning()
        showDevicePicker = false
        pickerContinuation?.resume(throwing: BluetoothBridgeError.notFound("No device selected."))
        pickerContinuation = nil
    }

    // MARK: - GATT

    func connect(deviceId: String) async throws {
        try await ensurePoweredOn()
        guard let peripheral = peripheral(for: deviceId) else {
            throw BluetoothBridgeError.invalidDeviceId
        }
        peripheralsById[deviceId] = peripheral

        if connectedPeripheral?.identifier == peripheral.identifier,
           peripheral.state == .connected {
            return // already connected (idempotent)
        }

        connectedPeripheral = peripheral
        peripheral.delegate = self
        startConnectWatchdog()

        if peripheral.state != .connected {
            try await withCheckedThrowingContinuation { continuation in
                connectContinuation = continuation
                centralManager.connect(peripheral, options: nil)
            }
        }

        // Discover services + characteristics BEFORE resolving: the web UI
        // calls getPrimaryService immediately after gatt.connect() and the
        // board may still be attaching its GATT server.
        try await discoverAll()
    }

    func disconnect(deviceId: String) {
        guard let peripheral = connectedPeripheral,
              peripheral.state == .connected || peripheral.state == .connecting else {
            return
        }
        // didDisconnectPeripheral clears the state, fails pending operations
        // and fires the gattserverdisconnected event to the page.
        centralManager.cancelPeripheralConnection(peripheral)
    }

    func getPrimaryService(deviceId: String, serviceUuid: String) throws {
        let peripheral = try connectedPeripheralFor()
        guard peripheral.services?.contains(where: {
            $0.uuid.uuidString.caseInsensitiveCompare(serviceUuid) == .orderedSame
        }) == true else {
            throw BluetoothBridgeError.serviceNotFound("Service \(serviceUuid) not found")
        }
    }

    func getCharacteristic(deviceId: String, serviceUuid: String, characteristicUuid: String) throws {
        _ = try characteristic(deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
    }

    func startNotifications(deviceId: String, serviceUuid: String, characteristicUuid: String) throws {
        let characteristic = try characteristic(deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
        guard characteristic.properties.contains(.notify) || characteristic.properties.contains(.indicate) else {
            throw BluetoothBridgeError.bluetoothUnavailable(
                "Characteristic \(characteristicUuid) does not support notifications")
        }
        connectedPeripheral?.setNotifyValue(true, for: characteristic)
    }

    func stopNotifications(deviceId: String, serviceUuid: String, characteristicUuid: String) throws {
        let characteristic = try characteristic(deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
        connectedPeripheral?.setNotifyValue(false, for: characteristic)
    }

    func readValue(deviceId: String, serviceUuid: String, characteristicUuid: String) async throws -> Data {
        let characteristic = try characteristic(deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
        guard let peripheral = connectedPeripheral else {
            throw BluetoothBridgeError.notConnected
        }
        guard characteristic.properties.contains(.read) else {
            throw BluetoothBridgeError.bluetoothUnavailable(
                "Characteristic \(characteristicUuid) is not readable")
        }
        return try await withCheckedThrowingContinuation { continuation in
            readContinuation = continuation
            peripheral.readValue(for: characteristic)
        }
    }

    func writeValue(deviceId: String, serviceUuid: String, characteristicUuid: String,
                    data: Data, withResponse: Bool) async throws {
        let characteristic = try characteristic(deviceId: deviceId, serviceUuid: serviceUuid, characteristicUuid: characteristicUuid)
        guard let peripheral = connectedPeripheral else {
            throw BluetoothBridgeError.notConnected
        }

        // Pick the write type the board actually exposes: the API/CTRL
        // characteristics are write-with-response; the OTA DATA characteristic
        // also takes write-without-response for fast mode.
        let writeType: CBCharacteristicWriteType
        if withResponse {
            writeType = characteristic.properties.contains(.write) ? .withResponse : .withoutResponse
        } else {
            writeType = characteristic.properties.contains(.writeWithoutResponse) ? .withoutResponse : .withResponse
        }

        // Chunk to the iOS maximum so large payloads (OTA) never fail.
        let maximum = peripheral.maximumWriteValueLength(for: writeType)
        let chunkSize = maximum > 0 ? maximum : 512

        var offset = 0
        while offset < data.count {
            let end = Swift.min(offset + chunkSize, data.count)
            let chunk = data.subdata(in: offset..<end)
            if writeType == .withResponse {
                try await withCheckedThrowingContinuation { continuation in
                    writeContinuation = continuation
                    peripheral.writeValue(chunk, for: characteristic, type: writeType)
                }
            } else {
                peripheral.writeValue(chunk, for: characteristic, type: writeType)
            }
            offset = end
        }
    }

    func connectionState() -> (id: String, name: String)? {
        guard let peripheral = connectedPeripheral, peripheral.state == .connected else {
            return nil
        }
        return (peripheral.identifier.uuidString,
                connectedDeviceName ?? peripheral.name ?? "BLE Device")
    }

    // MARK: - internals

    private func connectedPeripheralFor() throws -> CBPeripheral {
        guard let peripheral = connectedPeripheral, peripheral.state == .connected else {
            throw BluetoothBridgeError.notConnected
        }
        return peripheral
    }

    private func characteristic(deviceId: String, serviceUuid: String, characteristicUuid: String) throws -> CBCharacteristic {
        let peripheral = try connectedPeripheralFor()
        guard let service = peripheral.services?.first(where: {
                $0.uuid.uuidString.caseInsensitiveCompare(serviceUuid) == .orderedSame
            }),
              let characteristic = service.characteristics?.first(where: {
                $0.uuid.uuidString.caseInsensitiveCompare(characteristicUuid) == .orderedSame
            }) else {
            throw BluetoothBridgeError.characteristicNotFound(
                "Characteristic \(characteristicUuid) not found")
        }
        return characteristic
    }

    private func discoverAll() async throws {
        if let services = connectedPeripheral?.services, !services.isEmpty {
            return // already discovered (e.g. iOS restored the connection)
        }
        try await withCheckedThrowingContinuation { continuation in
            serviceDiscoverContinuation = continuation
            connectedPeripheral?.discoverServices(nil)
        }
    }

    private func peripheral(for deviceId: String) -> CBPeripheral? {
        if let peripheral = peripheralsById[deviceId] {
            return peripheral
        }
        guard let uuid = UUID(uuidString: deviceId) else {
            return nil
        }
        return centralManager.retrievePeripherals(withIdentifiers: [uuid]).first
    }

    private func failPending(_ error: Error) {
        connectContinuation?.resume(throwing: error)
        connectContinuation = nil
        serviceDiscoverContinuation?.resume(throwing: error)
        serviceDiscoverContinuation = nil
        writeContinuation?.resume(throwing: error)
        writeContinuation = nil
        readContinuation?.resume(throwing: error)
        readContinuation = nil
    }

    // A board that powers off mid-connect or a GATT server that never
    // finishes attaching would otherwise hang the Connect button forever.
    private func startConnectWatchdog() {
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 15_000_000_000)
            guard connectedPeripheral != nil else { return }
            if connectContinuation != nil {
                failPending(BluetoothBridgeError.bluetoothUnavailable(
                    "Timed out connecting - is the board powered and in range?"))
            } else if serviceDiscoverContinuation != nil {
                failPending(BluetoothBridgeError.bluetoothUnavailable(
                    "Timed out discovering GATT services."))
            }
        }
    }

    private func startScanning() {
        isScanning = true
        // Scan everything and filter client-side: advertisement UUIDs arrive
        // in both 16-bit and 128-bit representations, and client-side
        // matching avoids those pitfalls entirely.
        centralManager.scanForPeripherals(withServices: nil, options: [
            CBCentralManagerScanOptionAllowDuplicatesKey: false,
        ])
    }

    private func stopScanning() {
        if isScanning {
            centralManager.stopScan()
            isScanning = false
        }
    }

    private func parseFilters(_ options: [String: Any]?) {
        scanFilters = []
        scanAcceptAll = false
        guard let options else { return }
        if options["acceptAllDevices"] as? Bool == true {
            scanAcceptAll = true
            return
        }
        if let filters = options["filters"] as? [[String: Any]] {
            for filter in filters {
                var scanFilter = ScanFilter()
                if let services = filter["services"] as? [String] {
                    for raw in services {
                        let uuid = CBUUID(string: raw).uuidString
                        if !uuid.isEmpty {
                            scanFilter.services.insert(uuid.lowercased())
                        }
                    }
                }
                scanFilter.namePrefix = (filter["namePrefix"] as? String ?? "").lowercased()
                scanFilters.append(scanFilter)
            }
        }
    }

    private func matchesScanFilter(name: String?, advertisementData: [String: Any]) -> Bool {
        if scanAcceptAll || scanFilters.isEmpty {
            return true
        }
        let lowerName = (name ?? "").lowercased()
        var advertised = Set<String>()
        if let services = advertisementData[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID] {
            for uuid in services where !uuid.uuidString.isEmpty {
                advertised.insert(uuid.uuidString.lowercased())
            }
        }
        if let overflow = advertisementData[CBAdvertisementDataOverflowServiceUUIDsKey] as? [CBUUID] {
            for uuid in overflow where !uuid.uuidString.isEmpty {
                advertised.insert(uuid.uuidString.lowercased())
            }
        }
        for scanFilter in scanFilters {
            let servicesOk = scanFilter.services.isEmpty
                || !scanFilter.services.isDisjoint(with: advertised)
            let nameOk = scanFilter.namePrefix.isEmpty || lowerName.hasPrefix(scanFilter.namePrefix)
            if servicesOk && nameOk {
                return true
            }
        }
        // HALMET family allowance: the board's name is stable even when an
        // advertisement quirk hides its service UUIDs - keep the picker
        // usable instead of showing an empty list.
        return lowerName.hasPrefix("navlink")
    }

    private func ensurePoweredOn() async throws {
        // The central reports .unknown/.resetting for a moment after launch;
        // give it a couple of seconds instead of failing the first tap.
        for _ in 0..<10 {
            switch centralManager.state {
            case .poweredOn:
                return
            case .unauthorized:
                throw BluetoothBridgeError.securityError(
                    "Bluetooth permission was denied. Enable it in the iPhone Settings for HALMET.")
            case .poweredOff:
                throw BluetoothBridgeError.bluetoothUnavailable(
                    "Bluetooth is turned off. Enable Bluetooth and try again.")
            case .unsupported:
                throw BluetoothBridgeError.bluetoothUnavailable(
                    "Bluetooth is not supported on this device.")
            case .resetting, .unknown:
                try? await Task.sleep(nanoseconds: 300_000_000)
                continue
            @unknown default:
                throw BluetoothBridgeError.bluetoothUnavailable("Bluetooth is unavailable.")
            }
        }
        throw BluetoothBridgeError.bluetoothUnavailable(
            "Bluetooth is not ready yet. Try again in a moment.")
    }

    private func emitEvent(_ event: [String: Any]) {
        eventSink?(event)
    }
}

// MARK: - CBCentralManagerDelegate

extension BleManager: CBCentralManagerDelegate {
    nonisolated func centralManagerDidUpdateState(_ central: CBCentralManager) {
        Task { @MainActor in
            if central.state != .poweredOn, isScanning {
                stopScanning()
            }
        }
    }

    nonisolated func centralManager(
        _ central: CBCentralManager,
        didDiscover peripheral: CBPeripheral,
        advertisementData: [String: Any],
        rssi RSSI: NSNumber,
    ) {
        let name = peripheral.name ?? advertisementData[CBAdvertisementDataLocalNameKey] as? String
        guard matchesScanFilter(name: name, advertisementData: advertisementData) else {
            return
        }
        Task { @MainActor in
            let device = DiscoveredDevice(
                id: peripheral.identifier.uuidString,
                name: name ?? "BLE Device",
                peripheral: peripheral,
            )
            peripheralsById[device.id] = peripheral
            if !discoveredDevices.contains(where: { $0.id == device.id }) {
                discoveredDevices.append(device)
            }
        }
    }

    nonisolated func centralManager(
        _ central: CBCentralManager,
        didConnect peripheral: CBPeripheral,
    ) {
        Task { @MainActor in
            connectContinuation?.resume()
            connectContinuation = nil
        }
    }

    nonisolated func centralManager(
        _ central: CBCentralManager,
        didFailToConnect peripheral: CBPeripheral,
        error: Error?,
    ) {
        Task { @MainActor in
            failPending(error ?? BluetoothBridgeError.notConnected)
        }
    }

    nonisolated func centralManager(
        _ central: CBCentralManager,
        didDisconnectPeripheral peripheral: CBPeripheral,
        error: Error?,
    ) {
        Task { @MainActor in
            guard connectedPeripheral?.identifier == peripheral.identifier else { return }
            connectedPeripheral = nil
            connectedDeviceName = nil
            failPending(error ?? BluetoothBridgeError.notConnected)
            emitEvent(["type": "disconnected", "deviceId": peripheral.identifier.uuidString])
        }
    }
}

// MARK: - CBPeripheralDelegate

extension BleManager: CBPeripheralDelegate {
    nonisolated func peripheral(
        _ peripheral: CBPeripheral,
        didDiscoverServices error: Error?,
    ) {
        Task { @MainActor in
            guard peripheral.identifier == connectedPeripheral?.identifier else { return }
            guard let continuation = serviceDiscoverContinuation else { return }
            if let error {
                serviceDiscoverContinuation = nil
                continuation.resume(throwing: error)
                return
            }
            let services = peripheral.services ?? []
            guard !services.isEmpty else {
                serviceDiscoverContinuation = nil
                continuation.resume(throwing: BluetoothBridgeError.serviceNotFound(
                    "Board exposes no GATT services"))
                return
            }
            // Fan out characteristic discovery; resume when the last lands.
            pendingCharacteristicDiscovery = services.count
            if pendingCharacteristicDiscovery == 0 {
                serviceDiscoverContinuation = nil
                continuation.resume()
                return
            }
            for service in services {
                peripheral.discoverCharacteristics(nil, for: service)
            }
        }
    }

    nonisolated func peripheral(
        _ peripheral: CBPeripheral,
        didDiscoverCharacteristicsFor service: CBService,
        error: Error?,
    ) {
        Task { @MainActor in
            guard peripheral.identifier == connectedPeripheral?.identifier else { return }
            pendingCharacteristicDiscovery -= 1
            guard pendingCharacteristicDiscovery <= 0 else { return }
            // Per-service errors are ignored on purpose: a service that fails
            // discovery simply has no characteristics, and the
            // getCharacteristic lookup will throw NotFound for it - correct
            // Web Bluetooth behavior (the UI's try/catch fallbacks rely on
            // exactly that).
            if let continuation = serviceDiscoverContinuation {
                serviceDiscoverContinuation = nil
                continuation.resume()
            }
        }
    }

    nonisolated func peripheral(
        _ peripheral: CBPeripheral,
        didUpdateValueFor characteristic: CBCharacteristic,
        error: Error?,
    ) {
        Task { @MainActor in
            guard peripheral.identifier == connectedPeripheral?.identifier else { return }
            if let continuation = readContinuation {
                readContinuation = nil
                if let error {
                    continuation.resume(throwing: error)
                } else if let value = characteristic.value {
                    continuation.resume(returning: value)
                } else {
                    continuation.resume(throwing: BluetoothBridgeError.notConnected)
                }
                return
            }
            guard error == nil, let data = characteristic.value,
                  let service = characteristic.service else { return }
            emitEvent([
                "type": "value",
                "deviceId": peripheral.identifier.uuidString,
                "serviceUuid": service.uuid.uuidString.lowercased(),
                "characteristicUuid": characteristic.uuid.uuidString.lowercased(),
                "data": data.base64EncodedString(),
            ])
        }
    }

    nonisolated func peripheral(
        _ peripheral: CBPeripheral,
        didWriteValueFor characteristic: CBCharacteristic,
        error: Error?,
    ) {
        Task { @MainActor in
            guard let continuation = writeContinuation else { return }
            writeContinuation = nil
            if let error {
                continuation.resume(throwing: error)
            } else {
                continuation.resume()
            }
        }
    }
}
