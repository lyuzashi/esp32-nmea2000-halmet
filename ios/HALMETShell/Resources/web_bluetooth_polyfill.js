/*
 * HALMET Web Bluetooth polyfill for the iOS shell app.
 *
 * Injected at document start by WebView.swift. Architecture from
 * joshmcarthur/yhk-mini-printer (MIT License); extended to the full GATT
 * surface lib/halmetWeb/web/ble-transport.js uses:
 *
 *   - requestDevice (filters/optionalServices/namePrefix/acceptAllDevices)
 *   - gatt.connect / gatt.disconnect / gatt.connected
 *   - getPrimaryService / getCharacteristic - rejecting when missing (the UI
 *     wraps optional services in try/catch and depends on that)
 *   - startNotifications / stopNotifications, with a notification buffer that
 *     flushes when the first listener attaches (closes the connect-time race
 *     where the board streams before addEventListener runs)
 *   - readValue, writeValue(WithResponse/WithoutResponse)
 *   - characteristicvaluechanged with event.target.value = DataView
 *   - gattserverdisconnected on the device
 *
 * GUARD: the polyfill only installs when the native handler exists - in a
 * plain Safari tab (the beacio flow) this file never takes effect, so
 * navigator.bluetooth stays exactly as the browser leaves it.
 */
(() => {
  'use strict';

  const HANDLER = 'halmetBluetooth';
  const bridge = () => globalThis.webkit?.messageHandlers?.[HANDLER];

  // Not inside the shell app: leave navigator.bluetooth alone.
  if (!bridge()) return;
  if (globalThis.__halmetBlePolyfillInstalled) return;
  // A real Web Bluetooth implementation always wins.
  if (navigator.bluetooth && typeof navigator.bluetooth.requestDevice === 'function') return;
  globalThis.__halmetBlePolyfillInstalled = true;

  let nextRequestId = 1;
  const pending = new Map();

  const uint8ArrayToBase64 = (bytes) => {
    const chunkSize = 0x8000;
    let binary = '';
    for (let i = 0; i < bytes.length; i += chunkSize) {
      binary += String.fromCharCode(...bytes.subarray(i, i + chunkSize));
    }
    return btoa(binary);
  };

  const base64ToUint8Array = (encoded) => {
    const binary = atob(encoded || '');
    const bytes = new Uint8Array(binary.length);
    for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
    return bytes;
  };

  const normUuid = (uuid) => String(uuid || '').toLowerCase();

  const callNative = (method, args) => new Promise((resolve, reject) => {
    const id = nextRequestId++;
    pending.set(id, { resolve, reject });
    bridge().postMessage({ id, method, args: args || {} });
  });

  // Wrappers are cached so repeated getPrimaryService/getCharacteristic calls
  // return the same object (Web Bluetooth semantics) - and so notifications
  // always route to the single live wrapper.
  const servicesByKey = new Map();
  const characteristicsByKey = new Map();
  const devicesById = new Map();

  class BluetoothRemoteGATTCharacteristic extends EventTarget {
    #deviceId;
    #serviceUuid;
    #characteristicUuid;
    #listeners = new Map();      // type -> Set<fn>, for spec listener dedupe
    #pendingNotifications = [];  // buffered until the first listener attaches
    value = null;                // DataView, set by notifications/reads

    constructor(deviceId, serviceUuid, characteristicUuid) {
      super();
      this.#deviceId = deviceId;
      this.#serviceUuid = serviceUuid;
      this.#characteristicUuid = characteristicUuid;
    }

    addEventListener(type, fn) {
      let set = this.#listeners.get(type);
      if (!set) {
        set = new Set();
        this.#listeners.set(type, set);
      }
      const duplicate = set.has(fn);
      set.add(fn);
      // Web Bluetooth semantics: adding the same callback twice for one type
      // is a no-op (EventTarget alone would double-deliver).
      if (!duplicate) super.addEventListener(type, fn);
      this._flushPending();
    }

    removeEventListener(type, fn) {
      const set = this.#listeners.get(type);
      if (set) set.delete(fn);
      super.removeEventListener(type, fn);
    }

    _hasListener(type) {
      const set = this.#listeners.get(type);
      return Boolean(set && set.size);
    }

    _flushPending() {
      if (!this._hasListener('characteristicvaluechanged')) return;
      const queued = this.#pendingNotifications;
      this.#pendingNotifications = [];
      for (const bytes of queued) this._deliver(bytes);
    }

    _deliver(bytes) {
      // Standalone copy: the UI reads event.target.value.buffer/byteOffset.
      const copy = bytes.slice();
      this.value = new DataView(copy.buffer, copy.byteOffset, copy.byteLength);
      this.dispatchEvent(new Event('characteristicvaluechanged'));
    }

    // Native event sink (BleManager -> bridge -> here).
    _onNotification(bytes) {
      if (this._hasListener('characteristicvaluechanged')) {
        this._deliver(bytes);
      } else {
        this.#pendingNotifications.push(bytes);
        if (this.#pendingNotifications.length > 64) this.#pendingNotifications.shift();
      }
    }

    async startNotifications() {
      await callNative('startNotifications', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: this.#characteristicUuid,
      });
      return this;
    }

    async stopNotifications() {
      await callNative('stopNotifications', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: this.#characteristicUuid,
      });
      return this;
    }

    async readValue() {
      const result = await callNative('readValue', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: this.#characteristicUuid,
      });
      if (result && result.data) {
        const bytes = base64ToUint8Array(result.data);
        const copy = bytes.slice();
        this.value = new DataView(copy.buffer, copy.byteOffset, copy.byteLength);
      }
      return this;
    }

    #toBytes(value) {
      if (value instanceof Uint8Array) return value;
      if (value instanceof ArrayBuffer) return new Uint8Array(value);
      if (ArrayBuffer.isView(value)) {
        return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
      }
      throw new TypeError('writeValue expects a buffer view');
    }

    writeValue(value) {
      return this.writeValueWithResponse(value);
    }

    writeValueWithResponse(value) {
      return callNative('writeValueWithResponse', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: this.#characteristicUuid,
        data: uint8ArrayToBase64(this.#toBytes(value)),
      });
    }

    writeValueWithoutResponse(value) {
      return callNative('writeValueWithoutResponse', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: this.#characteristicUuid,
        data: uint8ArrayToBase64(this.#toBytes(value)),
      });
    }
  }

  class BluetoothRemoteGATTService {
    #deviceId;
    #serviceUuid;

    constructor(deviceId, serviceUuid) {
      this.#deviceId = deviceId;
      this.#serviceUuid = serviceUuid;
    }

    async getCharacteristic(characteristicUuid) {
      const characteristicUuidNorm = normUuid(characteristicUuid);
      const key = this.#deviceId + '|' + this.#serviceUuid + '|' + characteristicUuidNorm;
      const cached = characteristicsByKey.get(key);
      if (cached) return cached;
      await callNative('getCharacteristic', {
        deviceId: this.#deviceId,
        serviceUuid: this.#serviceUuid,
        characteristicUuid: characteristicUuidNorm,
      });
      const characteristic = new BluetoothRemoteGATTCharacteristic(
        this.#deviceId, this.#serviceUuid, characteristicUuidNorm);
      characteristicsByKey.set(key, characteristic);
      return characteristic;
    }
  }

  class BluetoothRemoteGATTServer {
    #deviceId;
    #connected = false;

    constructor(deviceId) {
      this.#deviceId = deviceId;
    }

    get connected() {
      return this.#connected;
    }

    _setConnected(connected) {
      this.#connected = Boolean(connected);
    }

    async connect() {
      await callNative('gattConnect', { deviceId: this.#deviceId });
      this.#connected = true;
      return this;
    }

    async disconnect() {
      await callNative('gattDisconnect', { deviceId: this.#deviceId });
      this.#connected = false;
    }

    async getPrimaryService(serviceUuid) {
      const serviceUuidNorm = normUuid(serviceUuid);
      const key = this.#deviceId + '|' + serviceUuidNorm;
      const cached = servicesByKey.get(key);
      if (cached) return cached;
      await callNative('getPrimaryService', {
        deviceId: this.#deviceId,
        serviceUuid: serviceUuidNorm,
      });
      const service = new BluetoothRemoteGATTService(this.#deviceId, serviceUuidNorm);
      servicesByKey.set(key, service);
      return service;
    }
  }

  class BluetoothDevice extends EventTarget {
    #gatt;

    constructor(deviceId, name) {
      super();
      this.id = deviceId;
      this.name = name;
      this.#gatt = new BluetoothRemoteGATTServer(deviceId);
    }

    get gatt() {
      return this.#gatt;
    }

    _onDisconnected() {
      this.#gatt._setConnected(false);
      this.dispatchEvent(new Event('gattserverdisconnected'));
    }
  }

  const bluetooth = {
    async requestDevice(options) {
      const result = await callNative('requestDevice', { options: options || {} });
      const device = new BluetoothDevice(result.deviceId, result.name || 'BLE Device');
      devicesById.set(device.id, device);
      return device;
    },

    getDevices() {
      return Array.from(devicesById.values());
    },
  };

  // Native -> JS event router (called by BluetoothBridge via
  // window.__halmetBle.event(<json>)).
  globalThis.__halmetBle = {
    resolve(requestId, result) {
      const handlers = pending.get(requestId);
      if (!handlers) return;
      pending.delete(requestId);
      handlers.resolve(result);
    },

    reject(requestId, error) {
      const handlers = pending.get(requestId);
      if (!handlers) return;
      pending.delete(requestId);
      handlers.reject(new DOMException(
        (error && error.message) || 'Bluetooth operation failed',
        (error && error.name) || 'Error',
      ));
    },

    event(evt) {
      if (!evt) return;
      if (evt.type === 'value') {
        const key = evt.deviceId + '|' + normUuid(evt.serviceUuid) + '|' + normUuid(evt.characteristicUuid);
        const characteristic = characteristicsByKey.get(key);
        if (characteristic) characteristic._onNotification(base64ToUint8Array(evt.data));
      } else if (evt.type === 'disconnected') {
        const device = devicesById.get(evt.deviceId);
        if (device) device._onDisconnected();
      }
    },
  };

  try {
    Object.defineProperty(navigator, 'bluetooth', {
      configurable: true,
      enumerable: true,
      get: () => bluetooth,
    });
  } catch {
    navigator.bluetooth = bluetooth;
  }
})();
