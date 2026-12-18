import SwiftUI

@MainActor
struct BookmarkList: View {
    @ObservedObject var engine: EngineManager
    let quick: Bool
    @Environment(\.dismiss) private var dismiss
    @State private var editor: ConnectionEditor.Mode?
    @State private var pending: ServerBookmark?

    var body: some View {
        List {
            if engine.bookmarks.isEmpty {
                Text("暂无书签。可从当前连接创建一个书签。").foregroundStyle(.secondary)
            }
            ForEach(engine.bookmarks) { bookmark in
                HStack {
                    Button {
                        if engine.running { pending = bookmark }
                        else { select(bookmark) }
                    } label: {
                        HStack {
                            Image(systemName: "bookmark.fill").foregroundStyle(.teal)
                            VStack(alignment: .leading, spacing: 4) {
                                Text(bookmark.name).font(.headline)
                                Text(bookmark.hiddenAddressDisplay ? "已隐藏地址" : bookmark.address)
                                    .font(.caption).foregroundStyle(.secondary).privacySensitive()
                            }
                            Spacer()
                            if engine.settings.serverAddress == bookmark.address &&
                                engine.settings.nickname == bookmark.nickname {
                                Image(systemName: "checkmark").foregroundStyle(.teal)
                            }
                        }.contentShape(Rectangle())
                    }.buttonStyle(.plain).disabled(engine.busy)
                    if !quick {
                        Button { editor = .edit(bookmark) } label: {
                            Label("编辑", systemImage: "pencil").labelStyle(.iconOnly)
                        }.buttonStyle(.borderless)
                    }
                }
                .swipeActions {
                    if !quick {
                        Button("删除", role: .destructive) {
                            engine.bookmarks.removeAll { $0.id == bookmark.id }
                        }
                    }
                }
            }
            Button { editor = .new } label: { Label("新增书签", systemImage: "plus.circle.fill") }
        }
        .navigationTitle(quick ? "切换服务器" : "服务器书签")
        .toolbar {
            if quick {
                ToolbarItem(placement: .confirmationAction) { Button("完成") { dismiss() } }
            }
        }
        .sheet(item: $editor) { mode in ConnectionEditor(engine: engine, mode: mode) }
        .confirmationDialog("切换服务器会断开当前连接并停止共享。", isPresented: Binding(
            get: { pending != nil }, set: { if !$0 { pending = nil } }
        ), titleVisibility: .visible, presenting: pending) { bookmark in
            Button("断开并连接到 \(bookmark.name)") { select(bookmark) }
            Button("取消", role: .cancel) {}
        }
    }

    private func select(_ bookmark: ServerBookmark) {
        engine.switchServer(to: bookmark)
        if quick { dismiss() }
    }
}

@MainActor
struct ConnectionEditor: View {
    enum Mode: Identifiable {
        case current, new, edit(ServerBookmark)
        var id: String {
            switch self {
            case .current: return "连接设置"
            case .new: return "新增书签"
            case .edit: return "编辑书签"
            }
        }
    }

    @ObservedObject var engine: EngineManager
    let mode: Mode
    @Environment(\.dismiss) private var dismiss
    @State private var draft: ServerBookmark
    private var current: Bool {
        if case .current = mode { return true }
        return false
    }

    init(engine: EngineManager, mode: Mode) {
        self.engine = engine
        self.mode = mode
        let settings = engine.settings
        if case .edit(let bookmark) = mode {
            _draft = State(initialValue: bookmark)
        } else {
            _draft = State(initialValue: ServerBookmark(name: "", address: settings.serverAddress,
                nickname: settings.nickname, password: settings.serverPassword, defaultChannel: settings.defaultChannel))
        }
    }

    private var valid: Bool {
        !draft.nickname.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty &&
        (current || (!draft.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty &&
                     !draft.address.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty))
    }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    if !current { TextField("书签名称", text: $draft.name) }
                    TextField("服务器地址或域名", text: $draft.address).keyboardType(.URL)
                    TextField("登录昵称", text: $draft.nickname)
                    SecureField("服务器密码（可选）", text: $draft.password)
                    TextField("默认频道名称或 ID（可选）", text: $draft.defaultChannel)
                    if !current { Toggle("隐私隐藏地址", isOn: $draft.hiddenAddressDisplay) }
                } footer: {
                    Text("密码会随连接设置保存在本机偏好设置中。书签名称始终可见，请避免使用真实地址作为名称。")
                }
                if current {
                    Text("地址留空时仅接收画面，无法加入语音频道。")
                }
            }
            .textInputAutocapitalization(.never).autocorrectionDisabled()
            .navigationTitle(mode.id).navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("取消") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("保存", action: save).disabled(!valid || engine.busy || (current && engine.running))
                }
            }
        }
    }

    private func save() {
        draft.name = draft.name.trimmingCharacters(in: .whitespacesAndNewlines)
        draft.address = draft.address.trimmingCharacters(in: .whitespacesAndNewlines)
        draft.nickname = draft.nickname.trimmingCharacters(in: .whitespacesAndNewlines)
        switch mode {
        case .current: engine.useBookmark(draft)
        case .new: engine.bookmarks.append(draft)
        case .edit:
            if let index = engine.bookmarks.firstIndex(where: { $0.id == draft.id }) {
                engine.bookmarks[index] = draft
            }
        }
        dismiss()
    }
}
