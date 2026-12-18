import SwiftUI
import UIKit

@MainActor
struct ChatTabView: View {
    @ObservedObject var engine: EngineManager
    @EnvironmentObject private var navigation: ClientNavigation
    @State private var drafts = [String: String]()
    @State private var copied: String?
    @FocusState private var composing: Bool

    private var contacts: [TSClientNode] {
        engine.serverTree.channels.flatMap(\.clients).filter { $0.id != engine.serverTree.selfClientID }
    }

    private var names: [String: String] {
        var result = [String: String]()
        for message in engine.messages where !message.partnerKey.isEmpty {
            result[message.partnerKey] = message.partnerName
        }
        for contact in contacts { result[contact.conversationKey] = contact.nickname }
        return result
    }

    private var peer: TSClientNode? { contacts.first { $0.conversationKey == navigation.partner } }

    private var thread: String {
        switch navigation.scope {
        case .channel: return "channel:" + engine.currentChannelID
        case .server: return "server"
        case .direct: return "direct:" + navigation.partner
        }
    }

    private var visible: [TSChatMessage] {
        let channelID = engine.currentChannelID
        return engine.messages.filter { message in
            if navigation.scope == .direct {
                return !navigation.partner.isEmpty && message.partnerKey == navigation.partner
            }
            if navigation.scope == .channel && message.channelID != channelID { return false }
            return message.scope == navigation.scope.rawValue
        }
    }

    var body: some View {
        NavigationStack {
            VStack(spacing: 10) {
                Picker("聊天范围", selection: $navigation.scope) {
                    Text("频道").tag(ChatScope.channel)
                    Text("服务器").tag(ChatScope.server)
                    Text("私聊").tag(ChatScope.direct)
                }.pickerStyle(.segmented).padding(.horizontal)
                if navigation.scope == .direct {
                    partners
                } else {
                    Text(navigation.scope == .channel ? engine.currentChannel?.name ?? "尚未加入频道" : "服务器公共聊天")
                        .font(.caption).foregroundStyle(.secondary)
                }
                Divider()
                history
                composer
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle("聊天").navigationBarTitleDisplayMode(.inline)
            .onChange(of: engine.running) { if !$0 { drafts.removeAll() } }
            .onChange(of: engine.settings.serverAddress) { _ in drafts.removeAll() }
            .onChange(of: engine.messages.last?.id) { _ in
                // Successful sends are echoed by the core. Keep unsent drafts on failure.
                guard let sent = engine.messages.last, sent.outgoing, sent.scope != "poke" else { return }
                let key: String
                switch sent.scope {
                case "private": key = "direct:" + sent.partnerKey
                case "channel": key = "channel:" + sent.channelID
                default: key = "server"
                }
                if drafts[key]?.trimmingCharacters(in: .whitespacesAndNewlines) == sent.text {
                    drafts[key] = nil
                }
            }
            .onDisappear { composing = false }
        }
    }

    private var partners: some View {
        let options = names
        let online = Set(contacts.map(\.conversationKey))
        let keys = options.keys.sorted { (options[$0] ?? "") < (options[$1] ?? "") }
        return HStack {
            Menu {
                ForEach(keys, id: \.self) { key in
                    Button {
                        navigation.partner = key
                    } label: {
                        Label(options[key] ?? "", systemImage: online.contains(key) ? "person.fill" : "clock")
                    }
                }
            } label: {
                Label(options[navigation.partner] ?? "选择私聊对象", systemImage: "person.crop.circle")
                Image(systemName: "chevron.down").font(.caption)
            }.disabled(keys.isEmpty)
            if peer == nil && !navigation.partner.isEmpty { Text("离线").font(.caption).foregroundStyle(.secondary) }
        }
    }

    private var history: some View {
        let messages = visible
        return ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(spacing: 16) {
                    ForEach(messages) { message in
                        bubble(message).id(message.id)
                    }
                }.padding(.horizontal).padding(.vertical, 8)
            }
            .overlay {
                if messages.isEmpty {
                    Label(navigation.scope == .direct && navigation.partner.isEmpty ? "选择成员开始私聊" : "暂无消息",
                          systemImage: "bubble.left.and.bubble.right")
                        .foregroundStyle(.secondary)
                }
            }
            .scrollDismissesKeyboard(.interactively)
            .onAppear { if let last = messages.last { proxy.scrollTo(last.id, anchor: .bottom) } }
            .onChange(of: messages.last?.id) { id in
                if let id { proxy.scrollTo(id, anchor: .bottom) }
            }
        }
    }

    private func bubble(_ message: TSChatMessage) -> some View {
        let time = Date(timeIntervalSince1970: Double(message.timestampMS) / 1000)
        let outgoing = message.outgoing
        return VStack(alignment: outgoing ? .trailing : .leading, spacing: 5) {
            HStack {
                Text(message.senderName).bold()
                Text(time, style: .time).foregroundStyle(.secondary)
                if message.scope == "poke" {
                    Text("戳一下").foregroundStyle(.orange).padding(.horizontal, 6)
                        .background(.orange.opacity(0.12), in: Capsule())
                }
                if copied == message.id { Text("已复制").foregroundStyle(.teal) }
            }.font(.caption)
            Text(verbatim: message.text)
                .padding(.horizontal, 13).padding(.vertical, 10)
                .background(outgoing ? Color.teal.opacity(0.18) : Color(uiColor: .secondarySystemGroupedBackground),
                            in: RoundedRectangle(cornerRadius: 16))
                .onTapGesture { copy(message) }
                .contextMenu {
                    Button { copy(message) } label: { Label("复制", systemImage: "doc.on.doc") }
                    Button {
                        drafts[thread] = "> \(message.senderName): \(message.text)\n" + (drafts[thread] ?? "")
                        composing = true
                    } label: { Label("引用回复", systemImage: "arrowshape.turn.up.left") }
                }
        }
        .padding(outgoing ? .leading : .trailing, 38)
        .frame(maxWidth: .infinity, alignment: outgoing ? .trailing : .leading)
    }

    private func copy(_ message: TSChatMessage) {
        UIPasteboard.general.string = message.text
        copied = message.id
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) {
            if copied == message.id { copied = nil }
        }
    }

    private var composer: some View {
        let key = thread
        let enabled = engine.status.connected && (navigation.scope != .direct || peer != nil)
        let text = (drafts[key] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        return HStack(alignment: .bottom) {
            TextField(enabled ? "输入消息" : "等待连接或选择在线成员",
                      text: Binding(get: { drafts[key] ?? "" }, set: { drafts[key] = $0 }), axis: .vertical)
                .lineLimit(1...5).focused($composing).disabled(!enabled)
                .padding(11).background(.background, in: RoundedRectangle(cornerRadius: 18))
            Button {
                switch navigation.scope {
                case .channel: engine.sendChannelMessage(text)
                case .server: engine.sendServerMessage(text)
                case .direct:
                    guard let peer else { return }
                    engine.sendPrivateMessage(clientID: peer.id, text: text)
                }
            } label: {
                Image(systemName: "arrow.up.circle.fill").font(.largeTitle).frame(width: 44, height: 44)
            }
            .accessibilityLabel("发送")
            .disabled(!enabled || engine.busy || text.isEmpty)
        }.padding(.horizontal).padding(.bottom, 6)
    }
}
