import Foundation
import Network

// The broadcast extension always connects to localhost:12346. Only instantiate
// this bridge for a custom core port. All connection state lives on one queue.
final class ReplayKitPortRelay {
    private let queue = DispatchQueue(label: "TS6USBStream.replaykit.port")
    private let listener: NWListener
    private let target: NWEndpoint.Port
    private var capture: NWConnection?
    private var core: NWConnection?
    private var stopped = false

    init(port: Int, report: @escaping (String) -> Void) throws {
        guard (1...65535).contains(port),
              let target = NWEndpoint.Port(String(port)) else { throw NWError.posix(.EINVAL) }
        self.target = target
        let parameters = NWParameters.tcp
        parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: 12346)
        parameters.allowLocalEndpointReuse = true
        listener = try NWListener(using: parameters)
        listener.newConnectionHandler = { [weak self] link in
            guard let self, !self.stopped else { link.cancel(); return }
            self.accept(link)
        }
        listener.stateUpdateHandler = { state in
            if case .failed(let error) = state { report("录制端口监听失败 · \(error.localizedDescription)") }
        }
        listener.start(queue: queue)
    }

    private func accept(_ link: NWConnection) {
        close()
        let destination = NWConnection(host: "127.0.0.1", port: target, using: .tcp)
        capture = link
        core = destination
        for connection in [link, destination] {
            connection.stateUpdateHandler = { [weak self, weak link] state in
                guard let self, let link, self.capture === link else { return }
                switch state {
                case .failed, .waiting, .cancelled: self.close()
                default: break
                }
            }
            connection.start(queue: queue)
        }
        pump(link, destination)
        pump(destination, link)
    }

    // Forward H.264/Opus and reverse keyframe requests with bounded backpressure.
    private func pump(_ source: NWConnection, _ sink: NWConnection) {
        source.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] data, _, done, error in
            guard let self, self.capture === source || self.core === source else { return }
            guard let data, !data.isEmpty, error == nil else { self.close(); return }
            sink.send(content: data, completion: .contentProcessed { [weak self] failure in
                guard let self, self.capture === source || self.core === source else { return }
                if done || failure != nil { self.close() }
                else { self.pump(source, sink) }
            })
        }
    }

    private func close() {
        capture?.cancel()
        core?.cancel()
        capture = nil
        core = nil
    }

    func stop() {
        queue.sync {
            stopped = true
            listener.cancel()
            close()
        }
    }
}
