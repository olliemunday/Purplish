import SwiftUI

// Settings > About: icon, name, version, and Legal Notices for everything Purplish ships or shows. Their text is
// THIRD_PARTY_NOTICES.md (its format is described at its top) plus the licence texts it names (legal/), all bundled.

/// One "###" entry of THIRD_PARTY_NOTICES.md.
struct LegalNotice: Identifiable {
    let id: Int
    var name: String
    var bullets: [String] = []
    var paragraphs: [String] = []
    var texts: [String] = []   // file names in the bundle

    /// The row's second line: the licence, without its link.
    var licence: String? {
        guard let l = bullets.first(where: { $0.hasPrefix("Licence: ") }) else { return nil }
        return l.dropFirst("Licence: ".count).components(separatedBy: ", http")[0]
    }
}

struct LegalGroup: Identifiable {
    let id: Int
    let title: String
    var notices: [LegalNotice] = []

    static let all: [LegalGroup] = parse(LegalText.load("THIRD_PARTY_NOTICES.md") ?? "")

    static func parse(_ md: String) -> [LegalGroup] {
        var groups: [LegalGroup] = []
        var comment = false
        var n = 0
        for raw in md.components(separatedBy: "\n") {
            let line = raw.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("<!--") { comment = true }
            if comment {
                if line.hasSuffix("-->") { comment = false }
                continue
            }
            if line.hasPrefix("### ") {
                guard let g = groups.indices.last else { continue }
                n += 1
                groups[g].notices.append(LegalNotice(id: n, name: String(line.dropFirst(4))))
            } else if line.hasPrefix("## ") {
                groups.append(LegalGroup(id: groups.count, title: String(line.dropFirst(3))))
            } else if !line.isEmpty, let g = groups.indices.last, let i = groups[g].notices.indices.last {
                if line.hasPrefix("Licence text: `") {
                    let path = line.dropFirst("Licence text: `".count).dropLast()
                    groups[g].notices[i].texts.append(String(path.split(separator: "/").last ?? path))
                } else if line.hasPrefix("- ") {
                    groups[g].notices[i].bullets.append(String(line.dropFirst(2)))
                } else {
                    groups[g].notices[i].paragraphs.append(line)
                }
            }
        }
        return groups
    }
}

enum LegalText {
    static func load(_ file: String) -> String? {
        Bundle.main.url(forResource: file, withExtension: nil).flatMap { try? String(contentsOf: $0, encoding: .utf8) }
    }

    /// The button for a licence text.
    static func title(_ file: String) -> String {
        switch file {
        case "LICENSE": return "GNU General Public License 3"
        case "COPYING": return "GNU General Public License 2"
        case "Apache-2.0.txt": return "Apache License 2.0"
        case "MPL-2.0.txt": return "Mozilla Public License 2.0"
        case "OFL-1.1.txt": return "SIL Open Font License 1.1"
        case "idevice-crates.txt": return "Library Licences"
        default: return "Licence"
        }
    }

    /// Paragraphs, with the fixed 72-column line breaks taken out so the text wraps to the screen.
    static func paragraphs(_ text: String) -> [String] {
        var out: [String] = []
        var cur = "", last = 0   // last: length of the line just added
        func flush() { if !cur.isEmpty { out.append(cur) }; cur = ""; last = 0 }
        for raw in text.components(separatedBy: "\n") {
            let line = raw.trimmingCharacters(in: .whitespaces)
            if line.isEmpty || line.allSatisfy({ "=-*".contains($0) }) { flush(); continue }
            let own = line.hasPrefix("- ") || line.hasPrefix("* ") || line.lowercased().hasPrefix("copyright")
            if cur.isEmpty { cur = line } else { cur += (last >= 45 && !own ? " " : "\n") + line }
            last = line.count
        }
        flush()
        return out
    }

    /// Plain text with its web addresses as links.
    static func linked(_ s: String) -> AttributedString {
        var a = AttributedString(s)
        guard let d = try? NSDataDetector(types: NSTextCheckingResult.CheckingType.link.rawValue) else { return a }
        for m in d.matches(in: s, range: NSRange(s.startIndex..., in: s)) {
            guard let u = m.url, u.scheme == "https" || u.scheme == "http",
                  let r = Range(m.range, in: s), s[r].hasPrefix("http"), let ar = Range(r, in: a) else { continue }
            a[ar].link = u
        }
        return a
    }
}

/// The notices, one row each, under their group titles. In a Form inside a NavigationStack.
struct LegalSections: View {
    var body: some View {
        ForEach(LegalGroup.all) { g in
            Section(g.title) {
                ForEach(g.notices) { n in
                    NavigationLink { LegalNoticePage(notice: n) } label: {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(n.name)
                            if let l = n.licence { Text(l).font(.footnote).foregroundStyle(.secondary) }
                        }
                    }
                }
            }
        }
    }
}

struct LegalNoticePage: View {
    let notice: LegalNotice
    var body: some View {
        Form {
            if !notice.bullets.isEmpty {
                Section {
                    ForEach(notice.bullets, id: \.self) { Text(LegalText.linked($0)).textSelection(.enabled) }
                }
            }
            if !notice.paragraphs.isEmpty {
                Section {
                    ForEach(notice.paragraphs, id: \.self) { Text(LegalText.linked($0)).textSelection(.enabled) }
                }
            }
            if !notice.texts.isEmpty {
                Section {
                    ForEach(notice.texts, id: \.self) { f in
                        NavigationLink(LegalText.title(f)) { LicenceTextPage(file: f) }
                    }
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle(notice.name)
        #if os(iOS)
        .navigationBarTitleDisplayMode(.inline)
        #endif
    }
}

/// A whole licence text. Lazy, one Text per paragraph: a single Text this long draws blank.
struct LicenceTextPage: View {
    let file: String
    @State private var paragraphs: [String] = []
    var body: some View {
        ScrollView {
            LazyVStack(alignment: .leading, spacing: 10) {
                ForEach(paragraphs.indices, id: \.self) { i in
                    Text(paragraphs[i]).font(.footnote).textSelection(.enabled)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding()
        }
        .navigationTitle(LegalText.title(file))
        #if os(iOS)
        .navigationBarTitleDisplayMode(.inline)
        #endif
        .task { if paragraphs.isEmpty { paragraphs = LegalText.paragraphs(LegalText.load(file) ?? "This text is missing from the app.") } }
    }
}

/// Icon, name and version: the top of About (iPhone and Mac).
struct AboutHeader: View {
    var body: some View {
        VStack(spacing: 6) {
            Self.icon.resizable().interpolation(.high).frame(width: 96, height: 96)   // art/icon-512.png
                .accessibilityHidden(true)
            Text("Purplish").font(.title2.bold())
            Text("Version \(SettingsPage.versionText.replacingOccurrences(of: "Purplish ", with: ""))")
                .font(.subheadline).foregroundStyle(.secondary)
        }
        .frame(maxWidth: .infinity)
    }

    private static var icon: Image {
        let path = Bundle.main.path(forResource: "icon-512", ofType: "png") ?? ""
        #if os(iOS)
        return Image(uiImage: UIImage(contentsOfFile: path) ?? UIImage())
        #else
        return Image(nsImage: NSImage(contentsOfFile: path) ?? NSApp.applicationIconImage)
        #endif
    }
}

/// The About page's way to the notices.
struct LegalNoticesLink: View {
    var body: some View { NavigationLink("Legal Notices") { LegalNoticesPage() } }
}

struct LegalNoticesPage: View {
    var body: some View {
        Form {
            Section {
                Text(LegalText.shortNotice).font(.footnote).foregroundStyle(.secondary)
            }
            LegalSections()
        }
        .formStyle(.grouped)
        .navigationTitle("Legal Notices")
        #if os(iOS)
        .navigationBarTitleDisplayMode(.inline)
        #endif
    }
}

/// Settings > About (iPhone, iPad). The Mac's About tab has the same header and link.
struct AboutPage: View {
    var body: some View {
        Form {
            Section { AboutHeader().listRowBackground(Color.clear) }
            Section { LegalNoticesLink() }
        }
        .formStyle(.grouped)
        .navigationTitle("About")
        #if os(iOS)
        .navigationBarTitleDisplayMode(.inline)
        #endif
    }
}

extension LegalText {
    static let shortNotice = "Copyright © 2026 Ollie Munday and the Purplish contributors. Purplish is free software under the GNU General Public License, version 3 or later. You may share and change it under that licence. It comes with no warranty. Not affiliated with Apple Inc."
}
