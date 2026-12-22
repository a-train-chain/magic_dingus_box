#include "media_browser/saved_lists.h"

#include <fstream>
#include <iterator>
#include <sstream>
#include <utility>

#include <json/json.h>

#include "app/media_info.h"  // write_file_durably

namespace media_browser {

SavedLists::SavedLists(std::string path_prefix, Sink sink)
    : prefix_(std::move(path_prefix)),
      sink_(sink ? std::move(sink) : Sink(&app::MediaInfoStore::write_file_durably)) {}

std::string SavedLists::path_for(const std::string& key) const {
    return prefix_ + key + ".json";
}

void SavedLists::load() {
    for (const char* key : kAllKeys) {
        std::ifstream f(path_for(key), std::ios::binary);
        if (!f) continue;
        std::string body((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        if (f.bad() || body.empty() || body.size() > kMaxBytes) continue;
        std::lock_guard<std::mutex> lk(mu_);
        bodies_.emplace(key, std::move(body));  // never over a newer save()
    }
}

std::string SavedLists::get(const std::string& key) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = bodies_.find(key);
    return it == bodies_.end() ? std::string{} : it->second;
}

void SavedLists::save(const std::string& key, std::string body) {
    if (body.empty() || body.size() > kMaxBytes) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::string& current = bodies_[key];
        if (current == body && dirty_.count(key) == 0) return;
        current = std::move(body);
        dirty_.insert(key);
    }
    // Outside mu_: with no thread to be had the job runs right here.
    worker_.submit([this] { return write_dirty(); });
}

void SavedLists::drop_entry(const std::string& key, int id) try {
    std::istringstream is(get(key));
    Json::Value all;
    std::string err;
    if (!Json::parseFromStream(Json::CharReaderBuilder(), is, &all, &err) ||
        !all.isArray()) {
        return;
    }
    Json::Value kept(Json::arrayValue);
    for (const auto& entry : all) {
        if (entry.isObject() && entry.get("id", 0).asInt() == id) continue;
        kept.append(entry);
    }
    if (kept.size() == all.size()) return;
    Json::StreamWriterBuilder compact;
    compact["indentation"] = "";
    save(key, Json::writeString(compact, kept));
} catch (const std::exception&) {
    // An odd shape: leave it for the next full list to replace.
}

bool SavedLists::write_dirty() {
    bool ok = true;
    std::set<std::string> todo;
    {
        std::lock_guard<std::mutex> lk(mu_);
        todo.swap(dirty_);
    }
    for (const auto& key : todo) {
        if (sink_(path_for(key), get(key))) continue;
        ok = false;
        std::lock_guard<std::mutex> lk(mu_);
        dirty_.insert(key);  // goes out with the next save
    }
    return ok;
}

bool is_empty_json_array(const std::string& body) {
    std::string bare;
    for (const char c : body) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        bare += c;
        if (bare.size() > 2) return false;
    }
    return bare == "[]";
}

}  // namespace media_browser
