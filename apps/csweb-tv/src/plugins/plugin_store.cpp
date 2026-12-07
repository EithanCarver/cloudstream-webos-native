// SPDX-License-Identifier: GPL-3.0-or-later
#include "plugins/plugin_store.hpp"

#include "core/sha256.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace csweb::plugins {

namespace {

using nlohmann::json;
using wnk::storage::Status;

constexpr const char *kReposKey = "csweb.repos.v1";
constexpr const char *kIndexKey = "csweb.plugins.v1";
constexpr const char *kLoadHintsKey = "csweb.loadhints.v1";

std::string blob_name(const std::string &id) { return "plugin-" + id; }

// On webOS, keep large plugin archives in the package's persistent .wnk-state directory.
// DB8 remains the small metadata store; one DB8 record per 32 KiB chunk does not scale well
// for a large plugin collection. The host test backend keeps using BlobStore.
std::string plugin_file_dir() {
    const std::string app_dir = wnk::storage::installed_app_dir();
    return app_dir.empty() ? std::string() : app_dir + "/.wnk-state/plugin-blobs";
}

bool ensure_plugin_file_dir(const std::string &dir) {
    if (dir.empty()) return false;
    const std::string state = dir.substr(0, dir.find_last_of('/'));
    if (::mkdir(state.c_str(), 0700) != 0 && errno != EEXIST) return false;
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat st{};
    return ::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool write_plugin_file(const std::string &path, const std::string &bytes, std::string *error) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (error) *error = std::string("open plugin file: ") + std::strerror(errno);
        return false;
    }
    size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (error) *error = std::string("write plugin file: ") + std::strerror(errno);
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        off += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        if (error) *error = std::string("sync plugin file: ") + std::strerror(errno);
        ::close(fd);
        ::unlink(tmp.c_str());
        return false;
    }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        if (error) *error = std::string("replace plugin file: ") + std::strerror(errno);
        ::unlink(tmp.c_str());
        return false;
    }
    const size_t slash = path.find_last_of('/');
    const std::string parent = slash == std::string::npos ? "." : path.substr(0, slash);
    const int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        ::fsync(dir_fd);
        ::close(dir_fd);
    }
    return true;
}

bool read_plugin_file(const std::string &path, std::string *bytes, std::string *error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (error) *error = std::string("open stored plugin: ") + std::strerror(errno);
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > (32u << 20)) {
        if (error) *error = "stored plugin file has an invalid size or type";
        ::close(fd);
        return false;
    }
    bytes->clear();
    bytes->reserve(static_cast<size_t>(st.st_size));
    char buf[16384];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            if (error) *error = std::string("read stored plugin: ") + std::strerror(errno);
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        bytes->append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
}

json to_json(const InstalledPlugin &p) {
    return {{"id", p.id}, {"internalName", p.internal_name}, {"name", p.name}, {"repositoryUrl", p.repository_url},
            {"url", p.url}, {"version", p.version}, {"sha256", p.sha256}, {"size", p.size}, {"tvTypes", p.tv_types},
            {"language", p.language}, {"iconUrl", p.icon_url}, {"enabled", p.enabled}};
}

InstalledPlugin from_json(const json &j) {
    InstalledPlugin p;
    p.id = j.value("id", "");
    p.internal_name = j.value("internalName", "");
    p.name = j.value("name", "");
    p.repository_url = j.value("repositoryUrl", "");
    p.url = j.value("url", "");
    p.version = j.value("version", 0);
    p.sha256 = j.value("sha256", "");
    p.size = j.value("size", 0LL);
    if (j.contains("tvTypes") && j["tvTypes"].is_array()) {
        for (const auto &t : j["tvTypes"]) if (t.is_string()) p.tv_types.push_back(t.get<std::string>());
    }
    p.language = j.value("language", "");
    p.icon_url = j.value("iconUrl", "");
    p.enabled = j.value("enabled", true);
    return p;
}

bool valid_id(const std::string &id) {
    if (id.size() != 16) return false;
    for (char c : id) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

}  // namespace

PluginStore::PluginStore(wnk::storage::KeyValueStore &kv) : kv_(kv), blobs_(kv, 32u << 20) {}

std::vector<RepositoryData> PluginStore::repositories() {
    std::vector<RepositoryData> out;
    wnk::storage::Entry e;
    if (kv_.get(kReposKey, &e) != Status::Ok) return out;
    const auto j = json::parse(e.value, nullptr, false);
    if (!j.is_array()) return out;
    for (const auto &r : j) {
        if (r.is_object() && r.contains("url")) out.push_back({r.value("name", ""), r.value("url", ""), r.value("iconUrl", "")});
    }
    return out;
}

bool PluginStore::save_repositories(const std::vector<RepositoryData> &repos, std::string *error) {
    json j = json::array();
    for (const auto &r : repos) j.push_back({{"name", r.name}, {"url", r.url}, {"iconUrl", r.icon_url}});
    const auto res = kv_.put(kReposKey, j.dump());
    if (res.status != Status::Ok && error) *error = wnk::storage::status_name(res.status);
    return res.status == Status::Ok;
}

std::vector<InstalledPlugin> PluginStore::installed() {
    std::vector<InstalledPlugin> out;
    wnk::storage::Entry e;
    if (kv_.get(kIndexKey, &e) != Status::Ok) return out;
    const auto j = json::parse(e.value, nullptr, false);
    if (!j.is_array()) return out;
    for (const auto &o : j) {
        if (!o.is_object()) continue;
        InstalledPlugin p = from_json(o);
        if (valid_id(p.id) && core::is_sha256_hex(p.sha256)) out.push_back(std::move(p));
    }
    return out;
}

std::string PluginStore::load_hints() {
    wnk::storage::Entry e;
    if (kv_.get(kLoadHintsKey, &e) != Status::Ok) return "{}";
    return e.value;
}

bool PluginStore::save_load_hints(const std::string &json_text, std::string *error) {
    const auto res = kv_.put(kLoadHintsKey, json_text);
    if (res.status != Status::Ok && error) *error = wnk::storage::status_name(res.status);
    return res.status == Status::Ok;
}

bool PluginStore::save_index(const std::vector<InstalledPlugin> &list, std::string *error) {
    json j = json::array();
    for (const auto &p : list) j.push_back(to_json(p));
    const auto res = kv_.put(kIndexKey, j.dump());
    if (res.status != Status::Ok && error) *error = wnk::storage::status_name(res.status);
    return res.status == Status::Ok;
}

bool PluginStore::install(const InstalledPlugin &record, const std::string &bytes, std::string *error) {
    if (!valid_id(record.id) || !core::is_sha256_hex(record.sha256)) {
        if (error) *error = "invalid plugin record";
        return false;
    }
    if (core::Sha256::hex(bytes) != record.sha256) {
        if (error) *error = "hash does not match the bytes";
        return false;
    }
    const std::string file_dir = plugin_file_dir();
    if (!file_dir.empty()) {
        if (!ensure_plugin_file_dir(file_dir) ||
            !write_plugin_file(file_dir + "/" + record.id + ".cs3", bytes, error)) {
            if (error && error->empty()) *error = "could not prepare persistent plugin directory";
            return false;
        }
    } else {
        const Status st = blobs_.put(blob_name(record.id), bytes);
        if (st != Status::Ok) {
            if (error) *error = std::string("store plugin: ") + wnk::storage::status_name(st);
            return false;
        }
    }
    auto list = installed();
    bool replaced = false;
    for (auto &p : list) {
        if (p.id == record.id) {
            p = record;
            replaced = true;
        }
    }
    if (!replaced) list.push_back(record);
    return save_index(list, error);
}

bool PluginStore::remove(const std::string &id, std::string *error) {
    auto list = installed();
    std::vector<InstalledPlugin> keep;
    for (auto &p : list) if (p.id != id) keep.push_back(std::move(p));
    if (!save_index(keep, error)) return false;
    const std::string file_dir = plugin_file_dir();
    if (!file_dir.empty()) ::unlink((file_dir + "/" + id + ".cs3").c_str());
    blobs_.remove(blob_name(id));  // also removes any pre-migration DB8 copy
    return true;
}

bool PluginStore::set_enabled(const std::string &id, bool enabled, std::string *error) {
    auto list = installed();
    for (auto &p : list) if (p.id == id) p.enabled = enabled;
    return save_index(list, error);
}

std::string PluginStore::materialize(const InstalledPlugin &p, const std::string &dir, std::string *error) {
    if (!valid_id(p.id)) {
        if (error) *error = "invalid plugin id";
        return {};
    }
    std::string bytes;
    const std::string file_dir = plugin_file_dir();
    const std::string file_path = file_dir.empty() ? std::string() : file_dir + "/" + p.id + ".cs3";
    bool have_file = false;
    if (!file_path.empty() && ::access(file_path.c_str(), F_OK) == 0) {
        have_file = read_plugin_file(file_path, &bytes, error);
        if (!have_file) return {};
    } else {
        const Status st = blobs_.get(blob_name(p.id), &bytes);
        if (st != Status::Ok) {
            if (error) *error = std::string("read plugin: ") + wnk::storage::status_name(st);
            return {};
        }
        // Verify the legacy DB8 copy before migration so a corrupt source is never
        // promoted to the durable file store or deleted.
        if (core::Sha256::hex(bytes) != p.sha256) {
            if (error) *error = "stored plugin does not match its recorded hash";
            return {};
        }
        // One-time migration for plugins installed by older builds. The DB8 copy is
        // removed only after the durable file has been written successfully.
        if (!file_path.empty()) {
            if (!ensure_plugin_file_dir(file_dir) || !write_plugin_file(file_path, bytes, error)) {
                if (error && error->empty()) *error = "could not migrate plugin to persistent file storage";
                return {};
            }
            blobs_.remove(blob_name(p.id));
        }
    }
    (void)have_file;
    if (core::Sha256::hex(bytes) != p.sha256) {
        if (error) *error = "stored plugin does not match its recorded hash";
        return {};
    }
    mkdir(dir.c_str(), 0700);
    const std::string path = dir + "/" + p.id + ".cs3";
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (error) *error = std::string("write plugin: ") + std::strerror(errno);
        return {};
    }
    size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (error) *error = std::string("write plugin: ") + std::strerror(errno);
            ::close(fd);
            ::unlink(tmp.c_str());
            return {};
        }
        off += size_t(n);
    }
    ::close(fd);
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (error) *error = std::string("write plugin: ") + std::strerror(errno);
        ::unlink(tmp.c_str());
        return {};
    }
    return path;
}

}  // namespace csweb::plugins
