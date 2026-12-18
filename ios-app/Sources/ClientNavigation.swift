import SwiftUI

enum ClientTab: Hashable { case channels, chat, share, settings }
enum ChatScope: String { case channel, server, direct }
enum ClientCover: String, Identifiable {
    case preview, watch, blackout
    var id: String { rawValue }
}

@MainActor
final class ClientNavigation: ObservableObject {
    @Published var tab: ClientTab = .channels
    @Published var scope: ChatScope = .channel
    @Published var partner = ""
    @Published var cover: ClientCover?

    func chat(with client: TSClientNode) {
        partner = client.conversationKey
        scope = .direct
        tab = .chat
    }

    func watch(_ stream: TSStreamNode, using engine: EngineManager) {
        guard engine.canWatch(stream) else { return }
        if engine.watchID.isEmpty { engine.startWatch(streamID: stream.id) }
        if engine.watchID == stream.id { cover = .watch }
    }
}

extension TSClientNode {
    var conversationKey: String { uid.isEmpty ? "client:\(id)" : "uid:\(uid)" }
}

extension EngineManager {
    var currentChannelID: String {
        serverTree.selfChannelID.isEmpty ? status.channelID : serverTree.selfChannelID
    }
    var currentChannel: TSChannelNode? { serverTree.channels.first { $0.id == currentChannelID } }
    var watchID: String { watchingStreamID.isEmpty ? joiningStreamID : watchingStreamID }
    var watchTitle: String {
        guard let stream = serverTree.streams.first(where: { $0.id == watchID }) else { return "屏幕共享" }
        return stream.publisherName.isEmpty ? stream.name : stream.publisherName
    }
    func canWatch(_ stream: TSStreamNode) -> Bool {
        running && status.connected && !stream.id.isEmpty && stream.publisherID != serverTree.selfClientID
            && (watchID.isEmpty || watchID == stream.id)
    }
}
