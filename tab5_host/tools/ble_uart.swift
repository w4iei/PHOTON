// A terminal on the Tab5's Bluetooth UART, for debugging without a cable. Finds the Tab5 by one of the names in deviceNames, prints what it
// says on stdout and sends what you type a line at a time. Comes back by itself after a reboot or a dropped link. Its own remarks go to stderr, so
// stdout can be saved as it is.
//
//   swift tools/ble_uart.swift
//   swift tools/ble_uart.swift | tee tab5.log
//
// Run it from Terminal.app, which macOS asks about the first time. From an app with no Bluetooth purpose string in its own Info.plist, such as
// Claude Code's terminal panel, macOS kills it at once with SIGABRT, whatever this code does.
import CoreBluetooth
import Foundation

// The Tab5 advertises only MIDI's service, since a second 128-bit UUID would not fit, and the names say which of the many MIDI devices it is.
let midiService = CBUUID(string: "03B80E5A-EDE8-4B33-A751-6CE34EC4C700")
let uartService = CBUUID(string: "6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
let uartWrite = CBUUID(string: "6E400002-B5A3-F393-E0A9-E50E24DCCA9E")
let uartNotify = CBUUID(string: "6E400003-B5A3-F393-E0A9-E50E24DCCA9E")
let deviceNames: Set<String> = ["PHOTON Host"]

func say(_ text: String) {
    FileHandle.standardError.write(Data("# \(text)\n".utf8))
}

final class Tunnel: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private var central: CBCentralManager!
    private var device: CBPeripheral?
    private var writer: CBCharacteristic?

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
    }

    private func look() {
        // CoreMIDI may already hold the link. It is then not advertising, and only this finds it.
        if let held = central.retrieveConnectedPeripherals(withServices: [midiService]).first(where: { deviceNames.contains($0.name ?? "") }) {
            take(held)
            return
        }
        say("looking for \(deviceNames.sorted().joined(separator: " or "))")
        central.scanForPeripherals(withServices: [midiService])
    }

    private func take(_ peripheral: CBPeripheral) {
        central.stopScan()
        device = peripheral
        peripheral.delegate = self
        central.connect(peripheral)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            look()
        case .unauthorized:
            say("this terminal app has no Bluetooth permission: System Settings, Privacy & Security, Bluetooth")
            exit(1)
        case .unsupported:
            say("no Bluetooth LE here")
            exit(1)
        case .poweredOff:
            say("Bluetooth is off")
        default:
            break
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        let name = advertisementData[CBAdvertisementDataLocalNameKey] as? String ?? peripheral.name ?? ""
        if deviceNames.contains(name) {
            say("found \(name) at \(RSSI) dBm")
            take(peripheral)
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        peripheral.discoverServices([uartService])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        say("could not connect: \(error?.localizedDescription ?? "no reason given")")
        writer = nil
        device = nil
        look()
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        say("link lost\(error.map { ": \($0.localizedDescription)" } ?? "")")
        writer = nil
        device = nil
        look()
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let service = peripheral.services?.first(where: { $0.uuid == uartService }) else {
            say("\(peripheral.name ?? "this device") has no UART: its firmware is too old")
            exit(1)
        }
        peripheral.discoverCharacteristics([uartWrite, uartNotify], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for characteristic in service.characteristics ?? [] {
            if characteristic.uuid == uartNotify {
                peripheral.setNotifyValue(true, for: characteristic)
            } else if characteristic.uuid == uartWrite {
                writer = characteristic
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: Error?) {
        if let error {
            say("could not listen: \(error.localizedDescription)")
        } else if characteristic.isNotifying {
            say("connected to \(peripheral.name ?? "the device"), ATT payload \(peripheral.maximumWriteValueLength(for: .withoutResponse)) bytes")
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if let value = characteristic.value {
            FileHandle.standardOutput.write(value)
        }
    }

    func send(_ data: Data) {
        guard let device, let writer else {
            say("not connected, so that was not sent")
            return
        }
        let room = device.maximumWriteValueLength(for: .withResponse)
        var rest = data[...]
        while !rest.isEmpty {
            device.writeValue(Data(rest.prefix(room)), for: writer, type: .withResponse)
            rest = rest.dropFirst(room)
        }
    }
}

let tunnel = Tunnel()

// End of input only stops the typing, so this can run in the background with its output going to a file.
let input = FileHandle.standardInput
input.readabilityHandler = { handle in
    let data = handle.availableData
    if data.isEmpty {
        handle.readabilityHandler = nil
    } else {
        DispatchQueue.main.async { tunnel.send(data) }
    }
}

RunLoop.main.run()
