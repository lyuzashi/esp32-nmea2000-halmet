import Foundation

// Persists the web UI URL (UserDefaults).
//
// The shell app is deliberately thin: the HALMET interface itself is loaded
// from this remote URL, so feature updates ship through web hosting (the dev
// proxy or the GitHub Pages deploy) and the app only needs rebuilding when
// the BLE bridge surface changes - which it no longer does for UI work.
final class SettingsStore {
    static let shared = SettingsStore()

    // Shipped default: the GitHub Pages deploy of this repo. Point the app at
    // your https dev proxy (…/halmet/) from the in-app settings while
    // iterating on the web UI - changes then show up on the next app reload
    // without any rebuild.
    static let defaultURLString = "https://lyuzashi.github.io/esp32-nmea2000-halmet/"

    private let key = "halmet.webURL"
    private let defaults = UserDefaults.standard

    var webURLString: String {
        get {
            let value = defaults.string(forKey: key) ?? ""
            return value.isEmpty ? SettingsStore.defaultURLString : value
        }
        set {
            defaults.set(newValue, forKey: key)
        }
    }
}
