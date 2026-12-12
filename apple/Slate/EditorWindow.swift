import SwiftUI

// The UserDefaults key for whether the Mac window shows the Files sidebar.
let filesVisibleKey = "Slate.showFiles"
// The text size in points for the source and preview, set from View > Bigger / Smaller.
let textSizeKey = "Slate.textSize"
let defaultTextSize = 13.0
let textSizeRange = 9.0...32.0
#if os(macOS)
private let tabHeight: CGFloat = 32
#else
private let tabHeight: CGFloat = 40
#endif

// The window chrome's type scale. The document (source and preview) follows the text size
// setting; the chrome keeps fixed native sizes. On the Mac that is the system's 13 pt for
// rows, tabs and fields and 11 pt for details, with symbols a step smaller than the text.
extension Font {
    #if os(macOS)
    static var chromeRow: Font { .body }                                  // 13 pt
    static var chromeTab: Font { .body }                                  // 13 pt
    static var chromeDetail: Font { .subheadline }                        // 11 pt
    static var chromeNote: Font { .subheadline }                          // 11 pt
    static var chromeIcon: Font { .system(size: 12) }
    static var chromeChevron: Font { .system(size: 9, weight: .bold) }
    #else
    static var chromeRow: Font { .body }
    static var chromeTab: Font { .callout }
    static var chromeDetail: Font { .caption }
    static var chromeNote: Font { .footnote }
    static var chromeIcon: Font { .body }
    static var chromeChevron: Font { .caption2.weight(.bold) }
    #endif
}

struct EditorWindow: View {
    @ObservedObject var model: EditorModel
    @ObservedObject var appearance: Appearance
    @ObservedObject var workspace: WorkspaceModel
    let pickFile: () -> Void
    let pickFolder: () -> Void
    let showInFolder: (ScopedURL) -> Void
    let settings: () -> Void
    #if os(macOS)
    // Shown and hidden from View > Show Files; the menu shares this setting.
    @AppStorage(filesVisibleKey) private var sidebar = true
    @AppStorage(textSizeKey) private var textSize = defaultTextSize
    #else
    @State private var sidebar = true
    #endif
    @State private var compactBrowser = false
    @State private var pendingSelection: URL?
    @State private var exportName = ""
    @State private var slider: Double?

    var body: some View {
        content
        .onChange(of: workspace.folderPicked) { sidebar = true; compactBrowser = true }
        .onChange(of: model.file?.url) { _, url in
            workspace.clearReveal()
            workspace.includeGrant(for: model.file)
            if let url, pendingSelection?.standardizedFileURL.path == url.standardizedFileURL.path {
                compactBrowser = false
                pendingSelection = nil
            }
        }
        .alert("Unsaved changes to \(model.title)", isPresented: $model.confirmDiscard) {
            Button("Keep Editing", role: .cancel) { model.cancelDiscard() }
            Button("Discard Changes", role: .destructive) { model.discard() }
        }
        .alert("Delete “\(model.deletion?.access.url.lastPathComponent ?? "")”?",
               isPresented: Binding(get: { model.deletion != nil }, set: { if !$0 { model.deletion = nil } }),
               presenting: model.deletion) { file in
            Button("Cancel", role: .cancel) {}
            Button("Delete", role: .destructive) { model.confirmDeletion(file, workspace: workspace) }
        } message: { file in
            if model.dirty && model.file?.url.standardizedFileURL.path == file.access.url.standardizedFileURL.path {
                Text("The file will be removed from its folder and its unsaved changes will be discarded.")
            } else { Text("The file will be removed from its folder.") }
        }
        .alert("Slate", isPresented: Binding(get: { model.errorMessage != nil },
                                            set: { if !$0 { model.errorMessage = nil } })) {
            Button("OK") { model.errorMessage = nil }
        } message: { Text(model.errorMessage ?? "") }
        .sheet(item: $model.renameTarget) { target in
            RenameFileForm(target: target) { nextName in
                model.confirmRename(target, newName: nextName, workspace: workspace)
            }
        }
        #if os(iOS)
        .onChange(of: model.needsSaveAs) { shown in
            if shown { exportName = model.file?.url.lastPathComponent ?? "Untitled.txt" }
        }
        .alert("Save As", isPresented: $model.needsSaveAs) {
            TextField("File name", text: $exportName)
            Button("Cancel", role: .cancel) {}
            Button("Choose Location") { model.prepareExport(named: exportName) }
        }
        #endif
    }

    // The document's tabs, text and page controls.
    private var viewer: some View {
        VStack(spacing: 0) {
            TabStrip(history: model.history, model: model, appearance: appearance, showInFolder: showInFolder)
            rule
            #if os(macOS)
            let size = min(max(textSize, textSizeRange.lowerBound), textSizeRange.upperBound)
            if model.preview && model.page.isUTF8 {
                PreviewView(
                    content: PreviewContent(model.pageRevision, appearance, editable: !model.busy && model.page.isUTF8, fontSize: size) {
                        model.currentPreviewMarkdown()
                    },
                    onEdit: { offset, erase, text, coalesce in
                        model.applyPreviewEdit(offset: offset, erase: erase, text: text, coalesce: coalesce)
                    }
                )
            } else {
                SourceView(model: model, appearance: appearance, textSize: size)
            }
            #else
            if model.preview && model.page.isUTF8 {
                PreviewView(
                    content: PreviewContent(model.pageRevision, appearance, editable: !model.busy && model.page.isUTF8) {
                        model.currentPreviewMarkdown()
                    },
                    onEdit: { offset, erase, text, coalesce in
                        model.applyPreviewEdit(offset: offset, erase: erase, text: text, coalesce: coalesce)
                    }
                )
            } else {
                SourceView(model: model, appearance: appearance)
            }
            #endif
            rule
            pageFooter
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }

    // The Mac window has no toolbar: files on the left, the document on the right,
    // and every command in the menu bar.
    @ViewBuilder private var content: some View {
        #if os(macOS)
        HSplitView {
            if sidebar {
                files(compact: false).frame(minWidth: 180, idealWidth: 260, maxWidth: 480, maxHeight: .infinity)
            }
            viewer.frame(minWidth: 320)
        }
        .foregroundStyle(appearance.color(.text))
        .background(appearance.color(.background))
        .navigationTitle(model.file == nil ? "Slate" : model.title)
        #else
        GeometryReader { geometry in
            let compact = geometry.size.width < 720
            VStack(spacing: 0) {
                toolbar(compact: compact)
                rule
                ZStack(alignment: .leading) {
                    HStack(spacing: 0) {
                        if !compact && sidebar {
                            files(compact: false).frame(width: 264)
                            Rectangle().fill(appearance.color(.border)).frame(width: 1)
                        }
                        viewer
                    }
                    .accessibilityHidden(compact && compactBrowser)
                    if compact && compactBrowser {
                        Button { compactBrowser = false } label: { Color.black.opacity(0.45) }
                            .buttonStyle(.plain).accessibilityLabel("Close Files")
                        files(compact: true)
                            .frame(width: min(322, geometry.size.width * 0.84))
                            .shadow(color: .black.opacity(0.25), radius: 8, x: 3)
                            .transition(.move(edge: .leading))
                    }
                }
            }
            .foregroundStyle(appearance.color(.text))
            .background(appearance.color(.background))
        }
        #endif
    }

    var rule: some View { Rectangle().fill(appearance.color(.border)).frame(height: 1) }

    #if os(iOS)
    private func toolbar(compact: Bool) -> some View {
        HStack(spacing: 12) {
            Button {
                withAnimation(.easeOut(duration: 0.18)) {
                    if compact { compactBrowser.toggle() } else { sidebar.toggle() }
                }
            } label: {
                Label("Files", systemImage: "line.3.horizontal")
                    .labelStyle(.titleAndIcon).font(.callout.weight(.semibold)).frame(minHeight: 44)
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Files")
            .accessibilityValue((compact ? compactBrowser : sidebar) ? "Expanded" : "Collapsed")
            .accessibilityIdentifier("files-toggle")
            if model.markdown {
                Picker("Document view", selection: $model.preview) {
                    Text("Source").tag(false)
                    Text("Preview").tag(true)
                }.pickerStyle(.segmented).frame(maxWidth: 170).disabled(!model.page.isUTF8)
            }
            Spacer(minLength: 0)
            if model.busy { ProgressView().controlSize(.small) }
            icon("square.and.arrow.down", "Save") { model.save() }.disabled(model.busy)
            Menu("File and appearance options", systemImage: "ellipsis.circle") {
                Button("New Document", systemImage: "doc.badge.plus") { model.newDocument() }
                Button("Open File…", systemImage: "doc") { pickFile() }
                Button("Open Folder…", systemImage: "folder") { pickFolder() }
                Button("Save As…", systemImage: "square.and.arrow.up") { model.needsSaveAs = true }
                if let file = model.file {
                    Button("Rename File…", systemImage: "pencil") { model.requestRename(file, tabID: model.history.active) }
                        .accessibilityIdentifier("current-rename-file").disabled(model.busy)
                    if let altExt = alternateTextExtension(for: file.url.lastPathComponent) {
                        let nextName = filenameWithExtension(file.url.lastPathComponent, extension: altExt)
                        Button("Rename to \(altExt)", systemImage: "arrow.left.arrow.right") {
                            model.confirmRename(FileRename(access: file, tabID: model.history.active), newName: nextName, workspace: workspace)
                        }
                        .accessibilityIdentifier("current-rename-ext").disabled(model.busy)
                    }
                    Button("Show in Folder", systemImage: "folder") { showInFolder(file) }.accessibilityIdentifier("current-show-folder")
                    Button("Delete File…", systemImage: "trash", role: .destructive) { model.requestDeletion(file, tabID: model.history.active) }
                        .accessibilityIdentifier("current-delete-file").disabled(model.busy)
                }
                Divider()
                Button("Appearance…", systemImage: "slider.horizontal.3") { settings() }
            }
            .labelStyle(.iconOnly)
            .frame(width: 44, height: 44)
            .contentShape(Rectangle())
            .accessibilityIdentifier("file-options")
        }
        .padding(.horizontal, 10)
        .frame(height: 46)
        .background(appearance.color(.surface))
    }
    #endif

    private func icon(_ symbol: String, _ label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            #if os(macOS)
            Image(systemName: symbol).font(.chromeIcon).frame(minWidth: 22, minHeight: 22).contentShape(Rectangle())
            #else
            Image(systemName: symbol).frame(minWidth: 30, minHeight: 36)
            #endif
        }
        .buttonStyle(.plain).accessibilityLabel(label).help(label)
    }

    private func files(compact: Bool) -> some View {
        FilesSidebar(workspace: workspace, model: model, appearance: appearance, pickFolder: pickFolder, showInFolder: showInFolder,
                     select: { row, access in
            workspace.clearReveal()
            if compact {
                if model.file?.url.standardizedFileURL.path == row.url.standardizedFileURL.path {
                    compactBrowser = false
                } else { pendingSelection = row.url }
            }
            if row.offset != nil || model.file?.url.standardizedFileURL.path != row.url.standardizedFileURL.path {
                model.open(row.url, workspace: access, offset: row.offset, length: row.matchLength)
            }
        }, selectTab: { tab in
            if compact {
                if model.history.active == tab.id { compactBrowser = false }
                else { pendingSelection = URL(fileURLWithPath: tab.path) }
            }
            model.showTab(tab)
        }, created: { url in if compact { pendingSelection = url } })
    }

    private var pageFooter: some View {
        VStack(spacing: 3) {
            if !model.page.isUTF8 {
                Text("This page contains invalid UTF-8 and is read-only.").font(.chromeDetail)
            }
            HStack(spacing: 8) {
                if model.hasPages {
                    icon("chevron.left", "Previous page") { model.previous() }.disabled(model.page.start == 0)
                    Slider(value: Binding(get: {
                        slider ?? Double(model.page.start) / Double(max(1, model.size - min(model.size, UInt64(Document.pageSize))))
                    }, set: { slider = $0 }), in: 0...1, onEditingChanged: { dragging in
                        if !dragging, let slider { model.seek(slider); self.slider = nil }
                    })
                    .accessibilityLabel("Document position")
                    #if os(macOS)
                    .controlSize(.small)
                    #endif
                    icon("chevron.right", "Next page") { model.next() }.disabled(model.page.end >= model.size)
                }
                Spacer(minLength: 0)
                #if os(macOS)
                if model.busy { ProgressView().controlSize(.small) }
                #endif
                Text(model.hasPages ? "\(model.page.start.formatted())–\(model.page.end.formatted()) / \(model.size.formatted()) B"
                                    : "\(model.size.formatted()) bytes")
                    .lineLimit(1).font(.chromeDetail.monospacedDigit()).foregroundStyle(appearance.color(.muted))
            }
        }
        #if os(macOS)
        .padding(.horizontal, 12).padding(.vertical, 4)
        #else
        .padding(.horizontal, 10).padding(.vertical, 5)
        #endif
        .background(appearance.color(.surface))
    }
}

struct TabStrip: View {
    @ObservedObject var history: NavigationHistory
    @ObservedObject var model: EditorModel
    @ObservedObject var appearance: Appearance

    let showInFolder: (ScopedURL) -> Void

    var body: some View {
        HStack(spacing: 0) {
            arrow("chevron.backward", "Go back", history.back)
            arrow("chevron.forward", "Go forward", history.forward)
            if history.hasEarlierTabs { stripButton(forward: false) }
            ScrollViewReader { scroll in
                ScrollView(.horizontal, showsIndicators: false) {
                    LazyHStack(spacing: 0) {
                        if history.active == nil { tab("Untitled", selected: true).id(-1) }
                        ForEach(history.visibleTabs) { item in
                            Button { model.showTab(item) } label: { tab(item.name, selected: history.active == item.id) }
                                .id(item.id).buttonStyle(.plain).help(item.path)
                                .contextMenu {
                                    Button("Show in Folder") {
                                        showInFolder(history.folderHint(for: item))
                                    }
                                }
                                .accessibilityIdentifier("document-tab-" + item.name)
                                .accessibilityAddTraits(history.active == item.id ? .isSelected : [])
                        }
                    }
                }
                .onChange(of: history.active) { id in scroll.scrollTo(id ?? -1, anchor: .center) }
            }
            if history.hasLaterTabs { stripButton(forward: true) }
        }
        .frame(height: tabHeight)
        .background(appearance.color(.surface))
    }

    private func stripButton(forward: Bool) -> some View {
        let label = forward ? "Show next group of tabs" : "Show previous group of tabs"
        return Button { history.shiftStrip(forward: forward) } label: {
            Image(systemName: forward ? "chevron.right.2" : "chevron.left.2").font(.chromeIcon).frame(width: 28, height: tabHeight - 2)
        }.buttonStyle(.plain).accessibilityLabel(label).help(label)
    }

    private func arrow(_ symbol: String, _ label: String, _ visit: Int?) -> some View {
        Button { if let visit { model.navigate(visit: visit) } } label: {
            Image(systemName: symbol).font(.chromeIcon).frame(width: 31, height: tabHeight - 2)
        }
        .buttonStyle(.plain).disabled(visit == nil || model.busy)
        .accessibilityLabel(label).help(label)
    }

    private func tab(_ name: String, selected: Bool) -> some View {
        HStack(spacing: 5) {
            if selected && model.dirty { Circle().fill(appearance.color(.accent)).frame(width: 6, height: 6).accessibilityLabel("Modified") }
            Text(name).lineLimit(1).font(.chromeTab)
        }
        .padding(.horizontal, 12).frame(height: tabHeight)
        .foregroundStyle(appearance.color(selected ? .text : .muted))
        .background(appearance.color(selected ? .background : .surface))
        .overlay(alignment: .bottom) {
            if selected { Rectangle().fill(appearance.color(.accent)).frame(height: 2) }
        }
        .contentShape(Rectangle())
    }
}

private struct RenameFileForm: View {
    let target: FileRename
    let submit: (String) -> Void
    @State private var name: String
    @FocusState private var editingName: Bool
    @Environment(\.dismiss) private var dismiss

    init(target: FileRename, submit: @escaping (String) -> Void) {
        self.target = target
        self.submit = submit
        _name = State(initialValue: target.currentName)
    }

    var body: some View {
        NavigationStack {
            Form {
                TextField("File name", text: $name)
                    .focused($editingName).autocorrectionDisabled().accessibilityIdentifier("rename-file-name")
                    #if os(iOS)
                    .textInputAutocapitalization(.never)
                    #endif
                HStack(spacing: 12) {
                    Text("Extension").foregroundStyle(.secondary)
                    Spacer()
                    Button(".md") {
                        if !name.isEmpty { name = filenameWithExtension(name, extension: ".md") }
                    }.buttonStyle(.bordered).accessibilityIdentifier("rename-ext-md")
                    Button(".txt") {
                        if !name.isEmpty { name = filenameWithExtension(name, extension: ".txt") }
                    }.buttonStyle(.bordered).accessibilityIdentifier("rename-ext-txt")
                }
            }.formStyle(.grouped)
            .navigationTitle("Rename File")
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Rename") {
                        dismiss()
                        submit(name)
                    }
                    .disabled(name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty || name == target.currentName)
                }
            }
        }
        .onAppear { editingName = true }
        #if os(macOS)
        .frame(minWidth: 360, minHeight: 190)
        #else
        .presentationDetents([.medium, .large])
        #endif
    }
}
