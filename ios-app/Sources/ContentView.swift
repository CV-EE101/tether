import SwiftUI

struct ContentView: View {
    @Environment(\.scenePhase) private var scenePhase
    @ObservedObject private var link = BraceletLink.shared
    @ObservedObject private var relay = Relay.shared
    @ObservedObject private var log = EventLog.shared
    @State private var serverURL = RelaySettings.serverURL
    @State private var pairingCode = ""
    @State private var pairingMessage = ""
    @State private var paired = RelaySettings.isPaired
    @State private var deviceId = RelaySettings.deviceId
    @State private var confirmForget = false

    var body: some View {
        NavigationStack {
            List {
                Section("Bracelet") {
                    row("Bluetooth", link.bluetoothState)
                    row("Link", link.linkState)
                    row("Listening", link.subscribed ? "Yes" : "No")
                    row("Last press", link.lastPress)
                    row("Last send", relay.lastDelivery)
                    Button("Reconnect") { link.reconnect() }
                    Button("Test flash on bracelet") { link.testFlash() }
                    Button("Forget bracelet", role: .destructive) { confirmForget = true }
                        .confirmationDialog("Forget this bracelet?", isPresented: $confirmForget,
                                            titleVisibility: .visible) {
                            Button("Forget bracelet", role: .destructive) { link.forgetBracelet() }
                        } message: {
                            Text("Unplug it first. The server pairing stays.")
                        }
                }

                Section {
                    TextField("https://tether-test.example.workers.dev", text: $serverURL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                        .keyboardType(.URL)
                        .onSubmit { RelaySettings.serverURL = serverURL }
                    if paired {
                        row("Paired as", "Bracelet \(deviceId)")
                        Button("Forget pairing", role: .destructive) {
                            relay.forgetPairing()
                            paired = false
                            deviceId = ""
                        }
                    } else {
                        TextField("One-time pairing code", text: $pairingCode)
                            .textInputAutocapitalization(.characters)
                            .autocorrectionDisabled()
                        Button("Pair") {
                            RelaySettings.serverURL = serverURL
                            pairingMessage = "Pairing..."
                            relay.pair(code: pairingCode) { message in
                                pairingMessage = message
                                paired = RelaySettings.isPaired
                                deviceId = RelaySettings.deviceId
                                if paired { pairingCode = "" }
                            }
                        }
                        .disabled(pairingCode.count < 10 || serverURL.isEmpty)
                    }
                    if !pairingMessage.isEmpty {
                        Text(pairingMessage).font(.caption).foregroundStyle(.secondary)
                    }
                } header: {
                    Text("Server")
                } footer: {
                    Text("Don't swipe Tether away in the app switcher: iOS then stops waking it for the bracelet until you open it again.")
                }

                Section("App expiry") {
                    Text(ExpiryWatch.shared.summary)
                }

                Section {
                    ForEach(log.entries) { entry in
                        VStack(alignment: .leading, spacing: 2) {
                            Text(entry.text).font(.callout)
                            Text(entry.date.formatted(date: .omitted, time: .standard))
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                } header: {
                    HStack {
                        Text("Log")
                        Spacer()
                        Button("Clear") { log.clear() }.font(.caption)
                    }
                }
            }
            .navigationTitle("Tether")
            .onChange(of: serverURL) { _, newValue in RelaySettings.serverURL = newValue }
            .onChange(of: scenePhase) { _, phase in
                if phase == .active { link.refreshIfNeeded() }
            }
        }
    }

    private func row(_ label: String, _ value: String) -> some View {
        HStack {
            Text(label)
            Spacer()
            Text(value)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.trailing)
        }
    }
}
