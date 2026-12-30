#include "board.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "json.hpp"

namespace fs = std::filesystem;
using nlohmann::json;

namespace luobo {
namespace {

constexpr const char* kTempSuffix = ".tmp";
constexpr const char* kTempFolderSuffix = ".zip.tmp";

std::string utf8Take(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

std::string jsonString(const std::string& s) { return json(s).dump(); }

// 数据目录下的子路径：Windows 上按 UTF-8 解释，中文名才不会变成乱码
fs::path pathOf(const fs::path& dir, const std::string& name) {
#ifdef _WIN32
    return dir / fs::u8path(name);
#else
    return dir / name;
#endif
}

std::string utf8Of(const fs::path& path) {
#ifdef _WIN32
    return path.u8string();
#else
    return path.string();
#endif
}

/** 扩展名（与安卓端一致：带点且不超过 12 个字符才算后缀）。 */
std::string extOf(const std::string& name) {
    const auto dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return std::string();
    if (name.size() - dot > 12) return std::string();
    return name.substr(dot);
}

std::string stemOf(const std::string& name) {
    const std::string ext = extOf(name);
    if (ext.empty()) return name;
    return name.substr(0, name.size() - ext.size());
}

uint16_t readU16(const unsigned char* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t readU32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool readAt(std::ifstream& in, uint64_t offset, unsigned char* out, size_t length) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in) return false;
    in.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(length));
    return static_cast<size_t>(in.gcount()) == length;
}

bool copyRange(std::ifstream& in, std::ofstream& out, uint64_t offset, uint64_t length) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in) return false;
    std::vector<char> buffer(256 * 1024);
    uint64_t remaining = length;
    while (remaining > 0) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, buffer.size()));
        in.read(buffer.data(), static_cast<std::streamsize>(want));
        const auto got = static_cast<size_t>(in.gcount());
        if (got == 0) return false;
        out.write(buffer.data(), static_cast<std::streamsize>(got));
        remaining -= got;
    }
    return true;
}

/** zip 条目名 → 安全的相对路径（拒绝绝对路径与 `..`）；越界返回空串。 */
std::string safeZipEntryPath(const std::string& raw) {
    std::string joined;
    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t slash = raw.find_first_of("/\\", pos);
        const std::string part =
            raw.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
        if (!part.empty() && part != ".") {
            if (part == "..") return std::string();
            if (part.size() >= 2 && part[1] == ':') return std::string();
            if (!joined.empty()) joined.push_back('/');
            joined += part;
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return joined;
}

/**
 * 解包 store（不压缩）模式的 zip 到 destDir。
 *
 * 客户端（网页 / 安卓）打包时都用 store 模式，所以这里不需要实现 inflate，
 * 直接按中央目录找到数据区间拷贝即可。遇到压缩条目直接跳过。
 */
bool unzipStored(const fs::path& zipPath, const fs::path& destDir) {
    std::ifstream in(zipPath, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff end = in.tellg();
    if (end < 22) return false;
    const uint64_t size = static_cast<uint64_t>(end);
    const uint64_t tailLen = std::min<uint64_t>(size, 66 * 1024);
    std::vector<unsigned char> tail(static_cast<size_t>(tailLen));
    if (!readAt(in, size - tailLen, tail.data(), tail.size())) return false;

    int64_t eocd = -1;
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (readU32(&tail[static_cast<size_t>(i)]) == 0x06054B50u) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) return false;
    const uint16_t count = readU16(&tail[static_cast<size_t>(eocd) + 10]);
    const uint32_t cdOffset = readU32(&tail[static_cast<size_t>(eocd) + 16]);
    if (count == 0xFFFF || cdOffset == 0xFFFFFFFFu) return false;  // 不支持 zip64

    uint64_t cursor = cdOffset;
    int extracted = 0;
    for (uint16_t i = 0; i < count; ++i) {
        unsigned char head[46];
        if (!readAt(in, cursor, head, sizeof(head))) break;
        if (readU32(head) != 0x02014B50u) break;
        const uint16_t method = readU16(head + 10);
        const uint32_t compSize = readU32(head + 20);
        const uint16_t nameLen = readU16(head + 28);
        const uint16_t extraLen = readU16(head + 30);
        const uint16_t commentLen = readU16(head + 32);
        const uint32_t localOffset = readU32(head + 42);
        if (nameLen == 0) break;
        std::string name(nameLen, '\0');
        if (!readAt(in, cursor + 46, reinterpret_cast<unsigned char*>(&name[0]), nameLen)) break;
        cursor += 46ull + nameLen + extraLen + commentLen;
        if (method != 0 || compSize == 0) continue;

        const std::string relative = safeZipEntryPath(name);
        if (relative.empty()) continue;
        unsigned char local[30];
        if (!readAt(in, localOffset, local, sizeof(local))) continue;
        if (readU32(local) != 0x04034B50u) continue;
        const uint16_t localNameLen = readU16(local + 26);
        const uint16_t localExtraLen = readU16(local + 28);
        const uint64_t dataOffset =
            static_cast<uint64_t>(localOffset) + 30 + localNameLen + localExtraLen;

        const fs::path target = pathOf(destDir, relative);
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) continue;
        if (!copyRange(in, out, dataOffset, compSize)) {
            out.close();
            fs::remove(target, ec);
            continue;
        }
        out.close();
        ++extracted;
    }
    return extracted > 0;
}

}  // namespace

std::string BoardItem::toJson() const {
    std::ostringstream out;
    out << '{'
        << "\"id\":" << jsonString(id)
        << ",\"kind\":" << jsonString(kind)
        << ",\"name\":" << jsonString(name)
        << ",\"text\":" << jsonString(text)
        << ",\"size\":" << size
        << ",\"mime\":" << jsonString(mime)
        << ",\"sender\":" << jsonString(sender)
        << ",\"senderId\":" << jsonString(senderId)
        << ",\"createdAt\":" << createdAt
        << ",\"state\":" << jsonString(state)
        << ",\"received\":" << received
        << ",\"fileName\":" << jsonString(fileName)
        << ",\"folder\":" << jsonString(folder)
        << '}';
    return out.str();
}

BoardRepository::BoardRepository(fs::path dir, size_t maxItems)
    : dir_(std::move(dir)), maxItems_(maxItems) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    std::lock_guard<std::mutex> lock(mu_);
    loadLocked();
    loadOrphanTempsLocked();
}

int64_t BoardRepository::nowMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string BoardRepository::newIdLocked() {
    static std::mt19937_64 rng(std::random_device{}());
    static const char* hex = "0123456789abcdef";
    std::string id;
    id.reserve(12);
    for (int i = 0; i < 12; ++i) id.push_back(hex[rng() & 0xF]);
    return id;
}

std::string BoardRepository::sanitizeFileName(const std::string& raw) {
    std::string name = raw;
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string out;
    out.reserve(name.size());
    for (char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool illegal = c < 0x20 || ch == '\\' || ch == '/' || ch == ':' || ch == '*' ||
                             ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|';
        out.push_back(illegal ? '_' : ch);
    }
    if (out.empty() || out == "." || out == "..") out = "file";
    if (out.size() > 120) out = utf8Take(out, 120);
    return out;
}

std::string BoardRepository::uniqueFileNameLocked(const std::string& rawName) const {
    const std::string safe = sanitizeFileName(rawName);
    const std::string stem = stemOf(safe);
    const std::string ext = extOf(safe);
    std::string candidate = safe;
    std::error_code ec;
    int n = 1;
    while (fs::exists(pathOf(dir_, candidate), ec)) {
        candidate = stem + " (" + std::to_string(n) + ")" + ext;
        ++n;
        if (n > 9999) break;
    }
    return candidate;
}

std::string BoardRepository::uniqueDirNameLocked(const std::string& rawName) const {
    const std::string safe = sanitizeFileName(rawName);
    std::error_code ec;
    if (!fs::exists(pathOf(dir_, safe), ec)) return safe;
    for (int n = 1; n <= 9999; ++n) {
        const std::string candidate = safe + " (" + std::to_string(n) + ")";
        if (!fs::exists(pathOf(dir_, candidate), ec)) return candidate;
    }
    return safe;
}

void BoardRepository::loadLocked() {
    const fs::path store = dir_ / "board.json";
    if (!fs::exists(store)) return;
    std::ifstream in(store);
    if (!in) return;
    json root;
    try {
        in >> root;
    } catch (...) {
        return;
    }
    version_ = root.value("version", 0ULL);
    items_.clear();
    index_.clear();
    if (!root.contains("items") || !root["items"].is_array()) return;
    for (const auto& j : root["items"]) {
        BoardItem item;
        item.id = j.value("id", "");
        item.kind = j.value("kind", "");
        item.name = j.value("name", "");
        item.text = j.value("text", "");
        item.size = j.value("size", 0ULL);
        item.mime = j.value("mime", "application/octet-stream");
        item.sender = j.value("sender", "");
        item.senderId = j.value("senderId", "");
        item.createdAt = j.value("createdAt", static_cast<int64_t>(0));
        item.state = j.value("state", std::string(kStateReady));
        item.received = j.value("received", 0ULL);
        item.fileName = j.value("fileName", "");
        item.folder = j.value("folder", "");
        if (item.id.empty()) continue;
        if (item.kind == kKindFile) {
            const bool exists = !item.fileName.empty() && fs::exists(pathOf(dir_, item.fileName));
            if (!exists) {
                if (item.state == kStateReceiving) continue;  // 半成品直接丢弃
                item.state = kStateFailed;
            }
        }
        index_[item.id] = items_.size();
        items_.push_back(std::move(item));
    }
}

void BoardRepository::persistLocked() {
    json root;
    root["version"] = version_;
    root["items"] = json::array();
    for (const auto& item : items_) {
        json j;
        j["id"] = item.id;
        j["kind"] = item.kind;
        j["name"] = item.name;
        j["text"] = item.text;
        j["size"] = item.size;
        j["mime"] = item.mime;
        j["sender"] = item.sender;
        j["senderId"] = item.senderId;
        j["createdAt"] = item.createdAt;
        j["state"] = item.state;
        j["received"] = item.received;
        j["fileName"] = item.fileName;
        j["folder"] = item.folder;
        root["items"].push_back(std::move(j));
    }
    const fs::path store = dir_ / "board.json";
    const fs::path tmp = dir_ / "board.json.tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << root.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    std::error_code ec;
    fs::rename(tmp, store, ec);
    if (ec) {
        fs::remove(store, ec);
        fs::rename(tmp, store, ec);
    }
}

void BoardRepository::removeFilesLocked(const BoardItem& item) {
    if (item.kind != kKindFile) return;
    std::error_code ec;
    if (!item.fileName.empty()) fs::remove(pathOf(dir_, item.fileName), ec);
    if (!item.folder.empty()) fs::remove_all(pathOf(dir_, item.folder), ec);
}

void BoardRepository::removeItemLocked(size_t index) {
    if (index >= items_.size()) return;
    removeFilesLocked(items_[index]);
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));
    index_.clear();
    for (size_t i = 0; i < items_.size(); ++i) index_[items_[i].id] = i;
}

uint64_t BoardRepository::currentVersion() {
    std::lock_guard<std::mutex> lock(mu_);
    return version_;
}

size_t BoardRepository::size() {
    std::lock_guard<std::mutex> lock(mu_);
    return items_.size();
}

std::vector<BoardItem> BoardRepository::listNewestFirst() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<BoardItem> out(items_.rbegin(), items_.rend());
    return out;
}

std::optional<BoardItem> BoardRepository::get(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    return items_[it->second];
}

std::optional<fs::path> BoardRepository::filePathFor(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    const BoardItem& item = items_[it->second];
    if (item.kind != kKindFile || item.fileName.empty()) return std::nullopt;
    return pathOf(dir_, item.fileName);
}

BoardItem BoardRepository::addText(const std::string& text, const std::string& sender,
                                   const std::string& senderId) {
    std::lock_guard<std::mutex> lock(mu_);
    BoardItem item;
    item.id = newIdLocked();
    item.kind = kKindText;
    item.name = utf8Take(text, 80);
    item.text = text;
    item.size = text.size();
    item.mime = "text/plain; charset=utf-8";
    item.sender = sender;
    item.senderId = senderId;
    item.createdAt = nowMillis();
    item.state = kStateReady;
    item.received = item.size;
    index_[item.id] = items_.size();
    items_.push_back(item);
    ++version_;
    while (items_.size() > maxItems_) removeItemLocked(0);
    persistLocked();
    return item;
}

std::pair<BoardItem, std::string> BoardRepository::beginFile(const std::string& name, uint64_t size,
                                                             const std::string& mime,
                                                             const std::string& sender,
                                                             const std::string& senderId,
                                                             const std::string& folder) {
    std::lock_guard<std::mutex> lock(mu_);
    BoardItem item;
    item.id = newIdLocked();
    item.kind = kKindFile;
    item.name = sanitizeFileName(name);
    item.size = size;
    item.mime = mime.empty() ? "application/octet-stream" : mime;
    item.sender = sender;
    item.senderId = senderId;
    item.createdAt = nowMillis();
    item.state = kStateReceiving;
    item.received = 0;
    item.folder = folder.empty() ? "" : sanitizeFileName(folder);
    // 传输前后同名：接收中写 <原文件名>.tmp，完成后改回原名（重名才追加序号）
    item.fileName = uniqueFileNameLocked(item.name + kTempSuffix);
    const fs::path path = pathOf(dir_, item.fileName);
    { std::ofstream out(path, std::ios::binary | std::ios::trunc); }
    index_[item.id] = items_.size();
    items_.push_back(item);
    ++version_;
    while (items_.size() > maxItems_) removeItemLocked(0);
    persistLocked();
    return {item, path.string()};
}

uint64_t BoardRepository::appendReceived(const std::string& id, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return 0;
    auto& item = items_[it->second];
    item.received += bytes;
    return item.received;
}

std::optional<BoardItem> BoardRepository::completeFile(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    auto& item = items_[it->second];
    if (item.kind != kKindFile) return std::nullopt;
    if (item.state == kStateReady) return item;
    const fs::path oldPath = pathOf(dir_, item.fileName);
    std::error_code ec;
    // 文件夹包：先解包成同名目录，再保留 zip（两者同名，删除记录时一起清理）
    if (!item.folder.empty() && fs::exists(oldPath, ec)) {
        const std::string dirName = uniqueDirNameLocked(item.folder);
        const fs::path targetDir = pathOf(dir_, dirName);
        fs::create_directories(targetDir, ec);
        if (unzipStored(oldPath, targetDir)) {
            item.folder = dirName;
        } else {
            fs::remove_all(targetDir, ec);
            item.folder.clear();
        }
    } else {
        item.folder.clear();
    }
    const std::string finalName = uniqueFileNameLocked(item.name);
    const fs::path finalPath = pathOf(dir_, finalName);
    fs::rename(oldPath, finalPath, ec);
    if (ec) {
        fs::copy_file(oldPath, finalPath, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::remove(oldPath, ec);
    }
    if (!ec) item.fileName = finalName;
    item.state = kStateReady;
    item.received = item.size;
    ++version_;
    persistLocked();
    return item;
}

std::optional<BoardItem> BoardRepository::failFile(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    const BoardItem item = items_[it->second];
    removeItemLocked(it->second);
    ++version_;
    persistLocked();
    return item;
}

bool BoardRepository::deleteItem(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return false;
    removeItemLocked(it->second);
    ++version_;
    persistLocked();
    return true;
}

std::optional<BoardItem> BoardRepository::resend(const std::string& id, const std::string& sender,
                                                 const std::string& senderId) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    const BoardItem original = items_[it->second];
    BoardItem item;
    item.id = newIdLocked();
    item.kind = original.kind;
    item.name = original.name;
    item.mime = original.mime;
    item.sender = sender;
    item.senderId = senderId;
    item.createdAt = nowMillis();
    item.state = kStateReady;
    if (original.isText()) {
        item.text = original.text;
        item.size = original.size;
        item.received = item.size;
    } else {
        const fs::path src = pathOf(dir_, original.fileName);
        if (!fs::exists(src)) return std::nullopt;
        const std::string target = uniqueFileNameLocked(original.name);
        std::error_code ec;
        fs::copy_file(src, pathOf(dir_, target), fs::copy_options::overwrite_existing, ec);
        if (ec) return std::nullopt;
        item.fileName = target;
        item.size = original.size;
        item.received = item.size;
        if (!original.folder.empty()) {
            // 「再次发送」文件夹条目：同时复制一份解包目录
            const std::string dirName = uniqueDirNameLocked(original.folder);
            const fs::path targetDir = pathOf(dir_, dirName);
            fs::create_directories(targetDir, ec);
            if (unzipStored(src, targetDir)) {
                item.folder = dirName;
            } else {
                fs::remove_all(targetDir, ec);
            }
        }
    }
    index_[item.id] = items_.size();
    items_.push_back(item);
    ++version_;
    while (items_.size() > maxItems_) removeItemLocked(0);
    persistLocked();
    return item;
}

bool BoardRepository::deleteFileOnly(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return false;
    auto& item = items_[it->second];
    if (item.kind != kKindFile) return false;
    removeFilesLocked(item);
    item.folder.clear();
    item.state = kStateFailed;
    ++version_;
    persistLocked();
    return true;
}

size_t BoardRepository::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    const size_t removed = items_.size();
    for (const auto& item : items_) removeFilesLocked(item);
    items_.clear();
    index_.clear();
    ++version_;
    persistLocked();
    return removed;
}

/**
 * 把上次异常退出留下的临时文件夹包（`xxx.zip.tmp`）加载进传输板。
 *
 * 这些文件是接收中断的残留：没有对应条目就一直躺在数据目录里越积越大，
 * 加载成「失败」条目后用户可以直接删除。
 */
void BoardRepository::loadOrphanTempsLocked() {
    std::error_code ec;
    if (!fs::is_directory(dir_, ec)) return;
    std::set<std::string> referenced;
    for (const auto& item : items_) {
        if (!item.fileName.empty()) referenced.insert(item.fileName);
    }
    const std::string suffix(kTempFolderSuffix);
    std::vector<fs::path> orphans;
    for (const auto& entry : fs::directory_iterator(dir_, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = utf8Of(entry.path().filename());
        if (name.size() <= suffix.size()) continue;
        if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        if (referenced.count(name) != 0) continue;
        orphans.push_back(entry.path());
    }
    if (orphans.empty()) return;
    std::sort(orphans.begin(), orphans.end(), [](const fs::path& a, const fs::path& b) {
        std::error_code e1;
        std::error_code e2;
        return fs::last_write_time(a, e1) < fs::last_write_time(b, e2);
    });
    for (const auto& path : orphans) {
        BoardItem item;
        item.id = newIdLocked();
        item.kind = kKindFile;
        const std::string fileName = utf8Of(path.filename());
        item.name = fileName.substr(0, fileName.size() - std::string(kTempSuffix).size());
        if (item.name.empty()) item.name = fileName;
        item.size = fs::file_size(path, ec);
        item.mime = "application/zip";
        item.sender = "本机残留";
        item.createdAt = nowMillis();
        item.state = kStateFailed;
        item.fileName = fileName;
        index_[item.id] = items_.size();
        items_.push_back(std::move(item));
    }
    ++version_;
    persistLocked();
}

}  // namespace luobo
