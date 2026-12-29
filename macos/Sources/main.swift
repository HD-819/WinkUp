import Cocoa
import ApplicationServices
import WebKit
import Vision
import SQLite3
import Carbon.HIToolbox

let kAppVersion = "1.4.2"

// MARK: - App Config & Storage (SQLite3)

struct AppConfig: Codable {
    var trigger_hold: Bool = true
    var hold_duration_ms: Int = 250
    var trigger_middle_click: Bool = false
    var trigger_ctrl_click: Bool = true
    var trigger_hotkey: Bool = true
    var hotkey_mode: String = "alt"
    var theme: String = "auto"
    var acrylic_enabled: Bool = true
    var incognito_mode: Bool = false
    var font_size: Int = 14
    var animations_enabled: Bool = true
    var preferred_source: String = "auto"
    var silent_on_close: Bool = true
    var onboarding_done: Bool = true
    var region: String = "cn"
    var ui_lang: String = "zh"
    var tts_source: String = "auto"
    var privacy_mode: Bool = false
    var enter_to_translate: Bool = true
    var geek_mode: Bool = false
    var ocr_hotkey_enabled: Bool = true
    var ocr_hotkey: String = "alt_s"
    var ocr_chord_enabled: Bool = false
    var ocr_provider: String = "apple_vision"
    var ocr_api_key: String = ""
    var popup_style_json: String = ""
    var online_fallback: Bool = true
    var online_engine: String = "google"
    var target_lang: String = "zh-CN"
    var api_endpoint: String = "https://api.openai.com/v1/chat/completions"
    var api_key: String = ""
    var api_model: String = "gpt-4o-mini"
    var blacklist: [String] = []
}

final class LocalStorage {
    private var db: OpaquePointer?
    private let queue = DispatchQueue(label: "win.funcdle.winkup.storage")

    init() {
        let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first!
        let dir = appSupport.appendingPathComponent("WinkUp", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let dbPath = dir.appendingPathComponent("userdata.sqlite").path
        if sqlite3_open(dbPath, &db) == SQLITE_OK {
            exec("""
                CREATE TABLE IF NOT EXISTS kv (key TEXT PRIMARY KEY, value TEXT);
                CREATE TABLE IF NOT EXISTS vocab_folders (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    name TEXT NOT NULL,
                    sort_order INTEGER DEFAULT 0,
                    created_at INTEGER DEFAULT 0
                );
                CREATE TABLE IF NOT EXISTS vocab (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    word TEXT UNIQUE NOT NULL,
                    phonetic TEXT DEFAULT '',
                    translation TEXT DEFAULT '',
                    source_dict TEXT DEFAULT '',
                    note TEXT DEFAULT '',
                    folder_id INTEGER DEFAULT 0,
                    created_at INTEGER DEFAULT 0
                );
                CREATE TABLE IF NOT EXISTS history (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    query TEXT NOT NULL,
                    summary TEXT DEFAULT '',
                    source_dict TEXT DEFAULT '',
                    is_word INTEGER DEFAULT 1,
                    created_at INTEGER DEFAULT 0
                );
            """)
        }
    }

    deinit { if db != nil { sqlite3_close(db) } }

    private func exec(_ sql: String) {
        guard let db = db else { return }
        sqlite3_exec(db, sql, nil, nil, nil)
    }

    func loadConfig() -> AppConfig {
        return queue.sync {
            guard let db = db else { return AppConfig() }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "SELECT value FROM kv WHERE key='config'", -1, &stmt, nil) == SQLITE_OK,
               sqlite3_step(stmt) == SQLITE_ROW,
               let cstr = sqlite3_column_text(stmt, 0),
               let data = String(cString: cstr).data(using: .utf8),
               let cfg = try? JSONDecoder().decode(AppConfig.self, from: data) {
                return cfg
            }
            return AppConfig()
        }
    }

    func saveConfig(_ cfg: AppConfig) {
        queue.sync {
            guard let db = db,
                  let data = try? JSONEncoder().encode(cfg),
                  let str = String(data: data, encoding: .utf8) else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO kv(key,value) VALUES('config',?)", -1, &stmt, nil) == SQLITE_OK {
                sqlite3_bind_text(stmt, 1, str, -1, unsafeBitCast(-1, to: sqlite3_destructor_type.self))
                sqlite3_step(stmt)
            }
        }
    }

    func addHistory(query: String, summary: String, source: String, isWord: Bool) -> Int64 {
        return queue.sync {
            guard let db = db else { return 0 }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            let sql = "INSERT INTO history(query,summary,source_dict,is_word,created_at) VALUES(?,?,?,?,?)"
            if sqlite3_prepare_v2(db, sql, -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, query, -1, transient)
                sqlite3_bind_text(stmt, 2, summary, -1, transient)
                sqlite3_bind_text(stmt, 3, source, -1, transient)
                sqlite3_bind_int(stmt, 4, isWord ? 1 : 0)
                sqlite3_bind_int64(stmt, 5, Int64(Date().timeIntervalSince1970))
                sqlite3_step(stmt)
                return sqlite3_last_insert_rowid(db)
            }
            return 0
        }
    }

    func removeHistory(id: Int64) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "DELETE FROM history WHERE id=?", -1, &stmt, nil) == SQLITE_OK {
                sqlite3_bind_int64(stmt, 1, id)
                sqlite3_step(stmt)
            }
        }
    }

    func clearHistory() { queue.sync { exec("DELETE FROM history;") } }

    func listHistory(limit: Int = 20, offset: Int = 0, search: String = "") -> [[String: Any]] {
        return queue.sync {
            guard let db = db else { return [] }
            var rows: [[String: Any]] = []
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            let sql = search.isEmpty
                ? "SELECT id,query,summary,source_dict,is_word,created_at FROM history ORDER BY id DESC LIMIT ? OFFSET ?"
                : "SELECT id,query,summary,source_dict,is_word,created_at FROM history WHERE query LIKE ? OR summary LIKE ? ORDER BY id DESC LIMIT ? OFFSET ?"
            if sqlite3_prepare_v2(db, sql, -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                if search.isEmpty {
                    sqlite3_bind_int(stmt, 1, Int32(limit))
                    sqlite3_bind_int(stmt, 2, Int32(offset))
                } else {
                    let pat = "%\(search)%"
                    sqlite3_bind_text(stmt, 1, pat, -1, transient)
                    sqlite3_bind_text(stmt, 2, pat, -1, transient)
                    sqlite3_bind_int(stmt, 3, Int32(limit))
                    sqlite3_bind_int(stmt, 4, Int32(offset))
                }
                while sqlite3_step(stmt) == SQLITE_ROW {
                    rows.append([
                        "id": sqlite3_column_int64(stmt, 0),
                        "query": sqlite3_column_text(stmt, 1).map { String(cString: $0) } ?? "",
                        "summary": sqlite3_column_text(stmt, 2).map { String(cString: $0) } ?? "",
                        "source_dict": sqlite3_column_text(stmt, 3).map { String(cString: $0) } ?? "",
                        "is_word": sqlite3_column_int(stmt, 4) != 0,
                        "created_at": sqlite3_column_int64(stmt, 5)
                    ])
                }
            }
            return rows
        }
    }

    func countHistory(search: String = "") -> Int {
        return queue.sync {
            guard let db = db else { return 0 }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            let sql = search.isEmpty
                ? "SELECT COUNT(*) FROM history"
                : "SELECT COUNT(*) FROM history WHERE query LIKE ? OR summary LIKE ?"
            if sqlite3_prepare_v2(db, sql, -1, &stmt, nil) == SQLITE_OK {
                if !search.isEmpty {
                    let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                    let pat = "%\(search)%"
                    sqlite3_bind_text(stmt, 1, pat, -1, transient)
                    sqlite3_bind_text(stmt, 2, pat, -1, transient)
                }
                if sqlite3_step(stmt) == SQLITE_ROW {
                    return Int(sqlite3_column_int64(stmt, 0))
                }
            }
            return 0
        }
    }

    func addVocab(word: String, phonetic: String, translation: String, source: String, note: String) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            let sql = """
                INSERT INTO vocab(word,phonetic,translation,source_dict,note,created_at)
                VALUES(?,?,?,?,?,?)
                ON CONFLICT(word) DO UPDATE SET
                    phonetic=excluded.phonetic,
                    translation=excluded.translation,
                    source_dict=excluded.source_dict,
                    note=CASE WHEN excluded.note <> '' THEN excluded.note ELSE vocab.note END
            """
            if sqlite3_prepare_v2(db, sql, -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, word, -1, transient)
                sqlite3_bind_text(stmt, 2, phonetic, -1, transient)
                sqlite3_bind_text(stmt, 3, translation, -1, transient)
                sqlite3_bind_text(stmt, 4, source, -1, transient)
                sqlite3_bind_text(stmt, 5, note, -1, transient)
                sqlite3_bind_int64(stmt, 6, Int64(Date().timeIntervalSince1970))
                sqlite3_step(stmt)
            }
        }
    }

    func removeVocab(word: String) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "DELETE FROM vocab WHERE LOWER(word)=LOWER(?)", -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, word, -1, transient)
                sqlite3_step(stmt)
            }
        }
    }

    func hasVocab(word: String) -> (Bool, String) {
        return queue.sync {
            guard let db = db else { return (false, "") }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "SELECT note FROM vocab WHERE LOWER(word)=LOWER(?)", -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, word, -1, transient)
                if sqlite3_step(stmt) == SQLITE_ROW {
                    let note = sqlite3_column_text(stmt, 0).map { String(cString: $0) } ?? ""
                    return (true, note)
                }
            }
            return (false, "")
        }
    }

    func listVocab() -> [[String: Any]] {
        return queue.sync {
            guard let db = db else { return [] }
            var rows: [[String: Any]] = []
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "SELECT id,word,phonetic,translation,source_dict,note,folder_id,created_at FROM vocab ORDER BY id DESC LIMIT 500", -1, &stmt, nil) == SQLITE_OK {
                while sqlite3_step(stmt) == SQLITE_ROW {
                    rows.append([
                        "id": sqlite3_column_int64(stmt, 0),
                        "word": sqlite3_column_text(stmt, 1).map { String(cString: $0) } ?? "",
                        "phonetic": sqlite3_column_text(stmt, 2).map { String(cString: $0) } ?? "",
                        "translation": sqlite3_column_text(stmt, 3).map { String(cString: $0) } ?? "",
                        "source_dict": sqlite3_column_text(stmt, 4).map { String(cString: $0) } ?? "",
                        "note": sqlite3_column_text(stmt, 5).map { String(cString: $0) } ?? "",
                        "folder_id": sqlite3_column_int64(stmt, 6),
                        "created_at": sqlite3_column_int64(stmt, 7)
                    ])
                }
            }
            return rows
        }
    }

    func listFolders() -> [[String: Any]] {
        return queue.sync {
            guard let db = db else { return [] }
            var rows: [[String: Any]] = []
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "SELECT id,name,sort_order,created_at FROM vocab_folders ORDER BY sort_order ASC, id ASC", -1, &stmt, nil) == SQLITE_OK {
                while sqlite3_step(stmt) == SQLITE_ROW {
                    rows.append([
                        "id": sqlite3_column_int64(stmt, 0),
                        "name": sqlite3_column_text(stmt, 1).map { String(cString: $0) } ?? "",
                        "sort_order": sqlite3_column_int(stmt, 2),
                        "created_at": sqlite3_column_int64(stmt, 3)
                    ])
                }
            }
            return rows
        }
    }

    func createFolder(name: String) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "INSERT INTO vocab_folders(name,created_at) VALUES(?,?)", -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, name, -1, transient)
                sqlite3_bind_int64(stmt, 2, Int64(Date().timeIntervalSince1970))
                sqlite3_step(stmt)
            }
        }
    }

    func renameFolder(id: Int64, name: String) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "UPDATE vocab_folders SET name=? WHERE id=?", -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_text(stmt, 1, name, -1, transient)
                sqlite3_bind_int64(stmt, 2, id)
                sqlite3_step(stmt)
            }
        }
    }

    func deleteFolder(id: Int64) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            if sqlite3_prepare_v2(db, "UPDATE vocab SET folder_id=0 WHERE folder_id=?", -1, &stmt, nil) == SQLITE_OK {
                sqlite3_bind_int64(stmt, 1, id)
                sqlite3_step(stmt)
            }
            sqlite3_finalize(stmt)
            if sqlite3_prepare_v2(db, "DELETE FROM vocab_folders WHERE id=?", -1, &stmt, nil) == SQLITE_OK {
                sqlite3_bind_int64(stmt, 1, id)
                sqlite3_step(stmt)
            }
            sqlite3_finalize(stmt)
        }
    }

    func moveVocab(word: String, folderId: Int64) {
        queue.sync {
            guard let db = db else { return }
            var stmt: OpaquePointer?
            defer { sqlite3_finalize(stmt) }
            if sqlite3_prepare_v2(db, "UPDATE vocab SET folder_id=? WHERE LOWER(word)=LOWER(?)", -1, &stmt, nil) == SQLITE_OK {
                let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
                sqlite3_bind_int64(stmt, 1, folderId)
                sqlite3_bind_text(stmt, 2, word, -1, transient)
                sqlite3_step(stmt)
            }
        }
    }
}

// MARK: - Translation Service

enum Translator {
    static func containsCJK(_ s: String) -> Bool {
        for scalar in s.unicodeScalars {
            if (0x4E00...0x9FFF).contains(scalar.value) { return true }
        }
        return false
    }

    static func translate(text: String, cfg: AppConfig, completion: @escaping (String, String, String) -> Void) {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { completion("", "", "Empty query"); return }
        let isZh = containsCJK(trimmed)
        let tl = isZh ? "en" : "zh-CN"

        if (cfg.online_engine == "openai" || cfg.online_engine == "deepseek" || cfg.online_engine == "qwen" || cfg.online_engine == "zhipu"),
           !cfg.api_key.isEmpty,
           let url = URL(string: cfg.api_endpoint) {
            var req = URLRequest(url: url, timeoutInterval: 15)
            req.httpMethod = "POST"
            req.setValue("Bearer \(cfg.api_key)", forHTTPHeaderField: "Authorization")
            req.setValue("application/json", forHTTPHeaderField: "Content-Type")
            let prompt = isZh
                ? "Translate the following Chinese text into natural English. Output ONLY the translation."
                : "Translate the following text into concise, natural Simplified Chinese. If it is a single English word, include part of speech and concise Chinese meanings. Output ONLY the translation."
            let payload: [String: Any] = [
                "model": cfg.api_model.isEmpty ? "gpt-4o-mini" : cfg.api_model,
                "temperature": 0.1,
                "messages": [
                    ["role": "system", "content": prompt],
                    ["role": "user", "content": trimmed]
                ]
            ]
            req.httpBody = try? JSONSerialization.data(withJSONObject: payload)
            URLSession.shared.dataTask(with: req) { data, _, err in
                if let data = data,
                   let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                   let choices = obj["choices"] as? [[String: Any]],
                   let msg = choices.first?["message"] as? [String: Any],
                   let content = msg["content"] as? String {
                    completion(content.trimmingCharacters(in: .whitespacesAndNewlines), "AI 翻译", "")
                    return
                }
                googleTranslate(trimmed: trimmed, tl: tl, completion: completion)
            }.resume()
            return
        }

        googleTranslate(trimmed: trimmed, tl: tl, completion: completion)
    }

    private static func googleTranslate(trimmed: String, tl: String, completion: @escaping (String, String, String) -> Void) {
        let encoded = trimmed.addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed) ?? trimmed
        let urlStr = "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl=\(tl)&dt=t&q=\(encoded)"
        guard let url = URL(string: urlStr) else { completion("", "在线翻译", "URL 无效"); return }
        var req = URLRequest(url: url, timeoutInterval: 10)
        req.setValue("Mozilla/5.0", forHTTPHeaderField: "User-Agent")
        URLSession.shared.dataTask(with: req) { data, _, _ in
            if let data = data,
               let arr = try? JSONSerialization.jsonObject(with: data) as? [Any],
               let segs = arr.first as? [[Any]] {
                let joined = segs.compactMap { $0.first as? String }.joined()
                if !joined.isEmpty {
                    completion(joined, "在线翻译 (Google)", "")
                    return
                }
            }
            // Fallback to MyMemory free endpoint (works globally including CN)
            let pair = tl == "en" ? "zh-CN|en" : "en|zh-CN"
            let mmUrlStr = "https://api.mymemory.translated.net/get?q=\(encoded)&langpair=\(pair)"
            guard let mmUrl = URL(string: mmUrlStr) else { completion("", "在线翻译", "翻译请求失败"); return }
            URLSession.shared.dataTask(with: mmUrl) { data2, _, _ in
                if let data2 = data2,
                   let obj = try? JSONSerialization.jsonObject(with: data2) as? [String: Any],
                   let rd = obj["responseData"] as? [String: Any],
                   let txt = rd["translatedText"] as? String, !txt.isEmpty {
                    completion(txt, "在线翻译", "")
                    return
                }
                completion("", "在线翻译", "网络请求失败，请检查网络连接或在设置中配置翻译接口")
            }.resume()
        }.resume()
    }
}

// MARK: - Lossless Clipboard Capture

enum ClipboardCapture {
    static func captureSelectedText() -> String {
        let pb = NSPasteboard.general
        let savedItems: [[NSPasteboard.PasteboardType: Data]] = (pb.pasteboardItems ?? []).map { item in
            var dict: [NSPasteboard.PasteboardType: Data] = [:]
            for t in item.types {
                if let d = item.data(forType: t) { dict[t] = d }
            }
            return dict
        }
        let changeBefore = pb.changeCount

        // Synthesize Cmd+C
        let src = CGEventSource(stateID: .combinedSessionState)
        let cDown = CGEvent(keyboardEventSource: src, virtualKey: CGKeyCode(kVK_ANSI_C), keyDown: true)
        let cUp   = CGEvent(keyboardEventSource: src, virtualKey: CGKeyCode(kVK_ANSI_C), keyDown: false)
        cDown?.flags = .maskCommand
        cUp?.flags = .maskCommand
        cDown?.post(tap: .cghidEventTap)
        cUp?.post(tap: .cghidEventTap)

        var captured = ""
        for _ in 0..<18 {
            usleep(6000)
            if pb.changeCount != changeBefore {
                captured = pb.string(forType: .string) ?? ""
                break
            }
        }

        // Restore original clipboard formats losslessly
        if pb.changeCount != changeBefore {
            pb.clearContents()
            if !savedItems.isEmpty {
                var newItems: [NSPasteboardItem] = []
                for dict in savedItems {
                    let item = NSPasteboardItem()
                    for (t, d) in dict { item.setData(d, forType: t) }
                    newItems.append(item)
                }
                pb.writeObjects(newItems)
            }
        }
        return captured.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

// MARK: - Native Apple Vision Screenshot OCR

enum VisionOCR {
    static func captureAndRecognize(completion: @escaping (String, NSPoint, String) -> Void) {
        let tmpPath = NSTemporaryDirectory() + "winkup_ocr_\(Int(Date().timeIntervalSince1970 * 1000)).png"
        DispatchQueue.global(qos: .userInitiated).async {
            let task = Process()
            task.executableURL = URL(fileURLWithPath: "/usr/sbin/screencapture")
            task.arguments = ["-i", "-s", "-x", tmpPath]
            try? task.run()
            task.waitUntilExit()

            let pt = NSEvent.mouseLocation
            guard FileManager.default.fileExists(atPath: tmpPath),
                  let nsImg = NSImage(contentsOfFile: tmpPath),
                  let cgImg = nsImg.cgImage(forProposedRect: nil, context: nil, hints: nil) else {
                try? FileManager.default.removeItem(atPath: tmpPath)
                return
            }
            defer { try? FileManager.default.removeItem(atPath: tmpPath) }

            let req = VNRecognizeTextRequest()
            req.recognitionLevel = .accurate
            req.recognitionLanguages = ["zh-Hans", "en-US"]
            req.usesLanguageCorrection = true

            let handler = VNImageRequestHandler(cgImage: cgImg, options: [:])
            do {
                try handler.perform([req])
                let obs = req.results ?? []
                let lines = obs.compactMap { $0.topCandidates(1).first?.string }
                let text = lines.joined(separator: "\n").trimmingCharacters(in: .whitespacesAndNewlines)
                if text.isEmpty {
                    completion("", pt, "选区内未识别到清晰文字")
                } else {
                    completion(text, pt, "")
                }
            } catch {
                completion("", pt, "Apple Vision OCR 识别失败：\(error.localizedDescription)")
            }
        }
    }
}

// MARK: - WebView Bridge Shim

let kWebViewBridgeJS = """
window.chrome = window.chrome || {};
window.chrome.webview = {
  _listeners: [],
  postMessage: function(msg) {
    if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.winkup) {
      window.webkit.messageHandlers.winkup.postMessage(typeof msg === 'string' ? msg : JSON.stringify(msg));
    }
  },
  addEventListener: function(type, fn) {
    if (type === 'message' && typeof fn === 'function') this._listeners.push(fn);
  }
};
window.__winkupDispatch = function(payload) {
  var ev = { data: payload };
  (window.chrome.webview._listeners || []).forEach(function(fn) {
    try { fn(ev); } catch (e) {}
  });
};
"""

// MARK: - AppDelegate

final class AppDelegate: NSObject, NSApplicationDelegate, WKScriptMessageHandler, NSWindowDelegate {
    private let storage = LocalStorage()
    private var config = AppConfig()
    private var paused = false
    private var popupPinned = false

    private var statusItem: NSStatusItem?
    private var consoleWindow: NSWindow?
    private var consoleWebView: WKWebView?
    private var popupPanel: NSPanel?
    private var popupWebView: WKWebView?
    private var popupAnchor: NSPoint = .zero
    private var globalKeyMonitor: Any?
    private var globalMouseMonitor: Any?

    private var uiDir: URL {
        Bundle.main.resourceURL!.appendingPathComponent("ui", isDirectory: true)
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        config = storage.loadConfig()
        setupStatusBar()
        setupPopupPanel()
        openConsoleWindow()
        setupGlobalMonitors()

        // Request Accessibility permission gently for global hotkey / selection capture
        let opts = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(opts)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return !config.silent_on_close
    }

    // MARK: Status Bar
    private func setupStatusBar() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let btn = statusItem?.button {
            if let img = NSImage(named: NSImage.Name("AppIcon")) ?? NSApp.applicationIconImage {
                img.size = NSSize(width: 18, height: 18)
                btn.image = img
            } else {
                btn.title = "W"
            }
            btn.toolTip = "WinkUp - 全局划词翻译"
        }
        rebuildStatusMenu()
    }

    private func rebuildStatusMenu() {
        let menu = NSMenu()
        menu.addItem(withTitle: "打开 WinkUp 控制台…", action: #selector(menuOpenConsole), keyEquivalent: "")
        menu.addItem(withTitle: "截图 OCR 翻译 (⌥S)", action: #selector(menuTriggerOCR), keyEquivalent: "")
        menu.addItem(.separator())

        let geekItem = NSMenuItem(title: "极客模式 (极简低占用)", action: #selector(menuToggleGeek), keyEquivalent: "")
        geekItem.state = config.geek_mode ? .on : .off
        menu.addItem(geekItem)

        let incItem = NSMenuItem(title: "无痕查词模式 (不计入历史)", action: #selector(menuToggleIncognito), keyEquivalent: "")
        incItem.state = config.incognito_mode ? .on : .off
        menu.addItem(incItem)

        let pauseItem = NSMenuItem(title: "暂停全局划词", action: #selector(menuTogglePause), keyEquivalent: "")
        pauseItem.state = paused ? .on : .off
        menu.addItem(pauseItem)

        menu.addItem(.separator())
        menu.addItem(withTitle: "退出 WinkUp", action: #selector(menuQuit), keyEquivalent: "q")
        statusItem?.menu = menu
    }

    @objc private func menuOpenConsole() { openConsoleWindow() }
    @objc private func menuTriggerOCR() { triggerOCR() }
    @objc private func menuToggleGeek() {
        config.geek_mode.toggle()
        storage.saveConfig(config)
        rebuildStatusMenu()
        sendConsoleFullState()
    }
    @objc private func menuToggleIncognito() {
        config.incognito_mode.toggle()
        storage.saveConfig(config)
        rebuildStatusMenu()
        sendConsoleFullState()
    }
    @objc private func menuTogglePause() {
        paused.toggle()
        rebuildStatusMenu()
    }
    @objc private func menuQuit() { NSApp.terminate(nil) }

    // MARK: WebView Helpers
    private func makeWebView(tag: String) -> WKWebView {
        let cfg = WKWebViewConfiguration()
        let ucc = WKUserContentController()
        ucc.addUserScript(WKUserScript(source: kWebViewBridgeJS, injectionTime: .atDocumentStart, forMainFrameOnly: false))
        ucc.add(self, name: "winkup")
        cfg.userContentController = ucc
        let wv = WKWebView(frame: .zero, configuration: cfg)
        wv.setValue(false, forKey: "drawsBackground")
        wv.identifier = NSUserInterfaceItemIdentifier(tag)
        return wv
    }

    private func postJSON(_ obj: [String: Any], to wv: WKWebView?) {
        guard let wv = wv,
              let data = try? JSONSerialization.data(withJSONObject: obj),
              let json = String(data: data, encoding: .utf8) else { return }
        DispatchQueue.main.async {
            wv.evaluateJavaScript("window.__winkupDispatch(\(json));", completionHandler: nil)
        }
    }

    // MARK: Console Window
    private func openConsoleWindow() {
        if let win = consoleWindow {
            win.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            sendConsoleFullState()
            return
        }
        let rect = NSRect(x: 0, y: 0, width: 1094, height: 692)
        let win = NSWindow(contentRect: rect, styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
        win.title = "WinkUp 控制台"
        win.center()
        win.delegate = self
        win.isReleasedWhenClosed = false

        let wv = makeWebView(tag: "console")
        wv.frame = win.contentView!.bounds
        wv.autoresizingMask = [.width, .height]
        win.contentView?.addSubview(wv)
        let url = uiDir.appendingPathComponent("console.html")
        wv.loadFileURL(url, allowingReadAccessTo: uiDir)

        consoleWindow = win
        consoleWebView = wv
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    // MARK: Popup Panel
    private func setupPopupPanel() {
        let panel = NSPanel(
            contentRect: NSRect(x: -2000, y: -2000, width: 372, height: 260),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.level = .floating
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = true
        panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]

        let visual = NSVisualEffectView(frame: panel.contentView!.bounds)
        visual.autoresizingMask = [.width, .height]
        visual.material = .popover
        visual.blendingMode = .behindWindow
        visual.state = .active
        visual.wantsLayer = true
        visual.layer?.cornerRadius = 14
        visual.layer?.masksToBounds = true
        panel.contentView?.addSubview(visual)

        let wv = makeWebView(tag: "popup")
        wv.frame = visual.bounds
        wv.autoresizingMask = [.width, .height]
        visual.addSubview(wv)
        let url = uiDir.appendingPathComponent("popup.html")
        wv.loadFileURL(url, allowingReadAccessTo: uiDir)

        popupPanel = panel
        popupWebView = wv
    }

    private func showPopup(at screenPt: NSPoint, payload: [String: Any]) {
        DispatchQueue.main.async {
            guard let panel = self.popupPanel else { return }
            self.popupAnchor = screenPt
            let w: CGFloat = self.config.geek_mode ? 344 : 372
            let h: CGFloat = self.config.geek_mode ? 200 : 260
            let screen = NSScreen.screens.first(where: { NSMouseInRect(screenPt, $0.frame, false) }) ?? NSScreen.main
            let vf = screen?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
            var x = screenPt.x - w / 2
            x = max(vf.minX + 12, min(x, vf.maxX - w - 12))
            var y = screenPt.y + 18
            if y + h > vf.maxY - 12 { y = screenPt.y - h - 18 }
            y = max(vf.minY + 12, y)

            panel.setFrame(NSRect(x: x, y: y, width: w, height: h), display: true)
            panel.orderFrontRegardless()
            self.postJSON(payload, to: self.popupWebView)
            self.postJSON(["type": "reveal"], to: self.popupWebView)
        }
    }

    private func hidePopup() {
        DispatchQueue.main.async {
            self.popupPinned = false
            self.popupPanel?.orderOut(nil)
        }
    }

    // MARK: Global Hotkeys & Dismiss
    private func setupGlobalMonitors() {
        globalKeyMonitor = NSEvent.addGlobalMonitorForEvents(matching: .keyDown) { [weak self] ev in
            guard let self = self, !self.paused else { return }
            let mods = ev.modifierFlags.intersection(.deviceIndependentFlagsMask)
            if ev.keyCode == UInt16(kVK_Escape), self.popupPanel?.isVisible == true {
                self.hidePopup()
                return
            }
            // Option + S -> Screenshot OCR
            if self.config.ocr_hotkey_enabled && mods == [.option] && ev.keyCode == UInt16(kVK_ANSI_S) {
                self.triggerOCR()
                return
            }
            // Option + D or Cmd + Shift + L -> Global selection lookup
            if self.config.trigger_hotkey &&
               ((mods == [.option] && ev.keyCode == UInt16(kVK_ANSI_D)) ||
                (mods == [.command, .shift] && ev.keyCode == UInt16(kVK_ANSI_L))) {
                let pt = NSEvent.mouseLocation
                DispatchQueue.global(qos: .userInitiated).async {
                    let text = ClipboardCapture.captureSelectedText()
                    if !text.isEmpty { self.runLookup(text: text, at: pt) }
                }
            }
        }

        globalMouseMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
            guard let self = self else { return }
            if let panel = self.popupPanel, panel.isVisible, !self.popupPinned {
                let pt = NSEvent.mouseLocation
                if !NSPointInRect(pt, panel.frame) {
                    self.hidePopup()
                }
            }
        }
    }

    private func triggerOCR() {
        hidePopup()
        VisionOCR.captureAndRecognize { [weak self] text, pt, err in
            guard let self = self else { return }
            if !err.isEmpty || text.isEmpty {
                let payload = self.buildLookupPayload(query: "截图 OCR", isWord: false, trans: "", source: "Apple Vision OCR", historyId: 0, error: err.isEmpty ? "未识别到清晰文字" : err)
                self.showPopup(at: pt, payload: payload)
            } else {
                self.runLookup(text: text, at: pt)
            }
        }
    }

    private func runLookup(text: String, at pt: NSPoint) {
        let isWord = !text.contains(" ") && text.count <= 32
        let loading = buildLookupPayload(query: text, isWord: isWord, trans: "", source: "", historyId: 0, error: "", pending: true)
        showPopup(at: pt, payload: loading)

        Translator.translate(text: text, cfg: config) { [weak self] trans, source, err in
            guard let self = self else { return }
            var hid: Int64 = 0
            if err.isEmpty && !trans.isEmpty && !self.config.incognito_mode && !self.config.privacy_mode {
                hid = self.storage.addHistory(query: text, summary: trans, source: source, isWord: isWord)
            }
            let payload = self.buildLookupPayload(query: text, isWord: isWord, trans: trans, source: source, historyId: hid, error: err)
            self.showPopup(at: pt, payload: payload)
            self.sendConsoleFullState()
        }
    }

    private func buildLookupPayload(query: String, isWord: Bool, trans: String, source: String, historyId: Int64, error: String, pending: Bool = false) -> [String: Any] {
        let (inVocab, note) = storage.hasVocab(word: query)
        var entries: [[String: Any]] = []
        if !trans.isEmpty {
            entries.append([
                "dict_id": "online",
                "dict_name": source,
                "word": query,
                "phonetic": "",
                "translation": trans,
                "definition": "",
                "pos": "",
                "tag": "",
                "exchange": "",
                "examples": [],
                "is_online": true
            ])
        }
        return [
            "type": "lookup_result",
            "query": query,
            "is_word": isWord,
            "entries": entries,
            "history_id": historyId,
            "in_vocab": inVocab,
            "vocab_note": note,
            "vocab_folder_id": 0,
            "incognito": config.incognito_mode || config.privacy_mode,
            "pending_online": pending,
            "theme": config.theme,
            "acrylic_enabled": config.acrylic_enabled && !config.geek_mode,
            "font_size": config.font_size,
            "animations_enabled": config.animations_enabled && !config.geek_mode,
            "geek_mode": config.geek_mode,
            "tts_source": config.tts_source,
            "region": config.region,
            "ui_lang": config.ui_lang,
            "privacy_mode": config.privacy_mode,
            "privacy_confirm": false,
            "popup_style_json": config.popup_style_json,
            "error": error
        ]
    }

    private func configDict() -> [String: Any] {
        guard let data = try? JSONEncoder().encode(config),
              let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return [:] }
        return dict
    }

    private func sendConsoleFullState() {
        guard consoleWebView != nil else { return }
        let payload: [String: Any] = [
            "type": "state",
            "app_version": kAppVersion,
            "config": configDict(),
            "catalog": [],
            "ocr_installed": true,
            "ocr_providers": ["winrt": true, "rapidocr": false, "ocrspace": false, "vision_ai": false],
            "vocab": storage.listVocab(),
            "vocab_folders": storage.listFolders(),
            "history": storage.listHistory(limit: 20, offset: 0),
            "history_total": storage.countHistory()
        ]
        postJSON(payload, to: consoleWebView)
    }

    // MARK: WKScriptMessageHandler
    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        guard let raw = message.body as? String,
              let data = raw.data(using: .utf8),
              let j = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let action = j["action"] as? String else { return }

        switch action {
        case "get_state":
            sendConsoleFullState()
        case "hide_to_tray":
            consoleWindow?.orderOut(nil)
        case "exit_app":
            NSApp.terminate(nil)
        case "close":
            hidePopup()
        case "set_pin":
            popupPinned = (j["pinned"] as? Bool) ?? false
        case "open_console":
            openConsoleWindow()
        case "copy_text":
            if let txt = j["text"] as? String {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(txt, forType: .string)
            }
        case "resize":
            if let panel = popupPanel, panel.isVisible {
                let w = CGFloat((j["width"] as? Int) ?? 372)
                let h = CGFloat(min(540, max(64, (j["height"] as? Int) ?? 220)))
                var f = panel.frame
                f.size = NSSize(width: w, height: h)
                panel.setFrame(f, display: true)
            }
        case "set_geek_mode":
            config.geek_mode = (j["enabled"] as? Bool) ?? false
            storage.saveConfig(config)
            rebuildStatusMenu()
            sendConsoleFullState()
        case "set_privacy_flags":
            config.incognito_mode = (j["incognito_mode"] as? Bool) ?? config.incognito_mode
            config.privacy_mode = (j["privacy_mode"] as? Bool) ?? config.privacy_mode
            if config.privacy_mode { config.incognito_mode = true }
            storage.saveConfig(config)
            rebuildStatusMenu()
            sendConsoleFullState()
        case "set_ui_lang":
            config.ui_lang = ((j["ui_lang"] as? String) == "en") ? "en" : "zh"
            storage.saveConfig(config)
            sendConsoleFullState()
        case "set_enter_to_translate":
            config.enter_to_translate = (j["enabled"] as? Bool) ?? true
            storage.saveConfig(config)
            sendConsoleFullState()
        case "save_popup_style":
            config.popup_style_json = (j["popup_style_json"] as? String) ?? ""
            storage.saveConfig(config)
            sendConsoleFullState()
        case "save_config":
            if let c = j["config"] as? [String: Any],
               let d = try? JSONSerialization.data(withJSONObject: c),
               let decoded = try? JSONDecoder().decode(AppConfig.self, from: d) {
                config = decoded
                storage.saveConfig(config)
                rebuildStatusMenu()
            }
            sendConsoleFullState()
        case "translate_input":
            let text = (j["text"] as? String) ?? ""
            let isWord = !text.contains(" ") && text.count <= 32
            Translator.translate(text: text, cfg: config) { [weak self] trans, source, err in
                guard let self = self else { return }
                var hid: Int64 = 0
                if err.isEmpty && !trans.isEmpty && !self.config.incognito_mode && !self.config.privacy_mode {
                    hid = self.storage.addHistory(query: text, summary: trans, source: source, isWord: isWord)
                }
                var payload = self.buildLookupPayload(query: text, isWord: isWord, trans: trans, source: source, historyId: hid, error: err)
                payload["type"] = "input_result"
                self.postJSON(payload, to: self.consoleWebView)
                self.sendConsoleFullState()
            }
        case "trigger_ocr":
            triggerOCR()
        case "toggle_vocab":
            let word = (j["word"] as? String) ?? ""
            let add = (j["add"] as? Bool) ?? true
            if add {
                storage.addVocab(
                    word: word,
                    phonetic: (j["phonetic"] as? String) ?? "",
                    translation: (j["translation"] as? String) ?? "",
                    source: (j["source_dict"] as? String) ?? "",
                    note: (j["note"] as? String) ?? ""
                )
            } else {
                storage.removeVocab(word: word)
            }
            sendConsoleFullState()
        case "remove_vocab":
            if let word = j["word"] as? String { storage.removeVocab(word: word); sendConsoleFullState() }
        case "create_vocab_folder":
            if let name = j["name"] as? String { storage.createFolder(name: name); sendConsoleFullState() }
        case "rename_vocab_folder":
            if let id = j["id"] as? Int64, let name = j["name"] as? String { storage.renameFolder(id: id, name: name); sendConsoleFullState() }
        case "delete_vocab_folder":
            if let id = j["id"] as? Int64 { storage.deleteFolder(id: id); sendConsoleFullState() }
        case "move_vocab_folder":
            if let word = j["word"] as? String, let fid = j["folder_id"] as? Int64 { storage.moveVocab(word: word, folderId: fid); sendConsoleFullState() }
        case "query_history":
            let search = (j["search"] as? String) ?? ""
            let limit = (j["limit"] as? Int) ?? 20
            let offset = (j["offset"] as? Int) ?? 0
            postJSON([
                "type": "history_page",
                "items": storage.listHistory(limit: limit, offset: offset, search: search),
                "total": storage.countHistory(search: search),
                "offset": offset,
                "search": search
            ], to: consoleWebView)
        case "remove_history":
            if let id = j["id"] as? Int64 { storage.removeHistory(id: id); sendConsoleFullState() }
        case "clear_history":
            storage.clearHistory()
            sendConsoleFullState()
        default:
            break
        }
    }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
