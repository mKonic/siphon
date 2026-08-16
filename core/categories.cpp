#include "core/categories.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <limits.h>

using nlohmann::json;

namespace siphon {
namespace {

// The extension, lowercased, without the dot. Empty when there is not one.
std::string extension_of(std::string_view filename) {
    // Only look after the last separator: a directory with a dot in its name
    // would otherwise donate its "extension" to a file that has none.
    const auto slash = filename.find_last_of('/');
    if (slash != std::string_view::npos) filename.remove_prefix(slash + 1);

    // And before the query string, for a filename derived straight from a URL.
    if (const auto q = filename.find('?'); q != std::string_view::npos)
        filename = filename.substr(0, q);

    const auto dot = filename.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == filename.size())
        return {};

    std::string ext(filename.substr(dot + 1));
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return ext;
}

struct Entry {
    const char* ext;
    FileCategory category;
};

// Kept flat and sorted by category rather than in five separate sets: it is read
// far more often than it is edited, and one list is one place to check whether
// an extension is already spoken for.
constexpr Entry kTable[] = {
    {"zip", FileCategory::Compressed},   {"rar", FileCategory::Compressed},
    {"7z", FileCategory::Compressed},    {"tar", FileCategory::Compressed},
    {"gz", FileCategory::Compressed},    {"bz2", FileCategory::Compressed},
    {"xz", FileCategory::Compressed},    {"zst", FileCategory::Compressed},
    {"tgz", FileCategory::Compressed},   {"lz", FileCategory::Compressed},
    {"lzma", FileCategory::Compressed},  {"cab", FileCategory::Compressed},

    {"pdf", FileCategory::Documents},    {"doc", FileCategory::Documents},
    {"docx", FileCategory::Documents},   {"xls", FileCategory::Documents},
    {"xlsx", FileCategory::Documents},   {"ppt", FileCategory::Documents},
    {"pptx", FileCategory::Documents},   {"odt", FileCategory::Documents},
    {"ods", FileCategory::Documents},    {"odp", FileCategory::Documents},
    {"epub", FileCategory::Documents},   {"mobi", FileCategory::Documents},
    {"djvu", FileCategory::Documents},   {"rtf", FileCategory::Documents},
    {"csv", FileCategory::Documents},    {"txt", FileCategory::Documents},

    {"mp3", FileCategory::Music},        {"flac", FileCategory::Music},
    {"wav", FileCategory::Music},        {"aac", FileCategory::Music},
    {"ogg", FileCategory::Music},        {"opus", FileCategory::Music},
    {"m4a", FileCategory::Music},        {"wma", FileCategory::Music},
    {"aiff", FileCategory::Music},       {"alac", FileCategory::Music},

    {"exe", FileCategory::Programs},     {"msi", FileCategory::Programs},
    {"dmg", FileCategory::Programs},     {"deb", FileCategory::Programs},
    {"rpm", FileCategory::Programs},     {"appimage", FileCategory::Programs},
    {"pkg", FileCategory::Programs},     {"apk", FileCategory::Programs},
    {"ipa", FileCategory::Programs},     {"iso", FileCategory::Programs},
    {"img", FileCategory::Programs},     {"run", FileCategory::Programs},
    {"flatpak", FileCategory::Programs}, {"snap", FileCategory::Programs},

    {"mp4", FileCategory::Video},        {"mkv", FileCategory::Video},
    {"avi", FileCategory::Video},        {"mov", FileCategory::Video},
    {"wmv", FileCategory::Video},        {"flv", FileCategory::Video},
    {"webm", FileCategory::Video},       {"m4v", FileCategory::Video},
    {"mpg", FileCategory::Video},        {"mpeg", FileCategory::Video},
    {"ts", FileCategory::Video},         {"m2ts", FileCategory::Video},
};

}  // namespace

FileCategory category_of(std::string_view filename) {
    const std::string ext = extension_of(filename);
    if (ext.empty()) return FileCategory::Other;
    for (const Entry& e : kTable)
        if (ext == e.ext) return e.category;
    return FileCategory::Other;
}

std::string category_dir(FileCategory category) {
    switch (category) {
        case FileCategory::Compressed: return "Compressed";
        case FileCategory::Documents:  return "Documents";
        case FileCategory::Music:      return "Music";
        case FileCategory::Programs:   return "Programs";
        case FileCategory::Video:      return "Video";
        case FileCategory::Other:      return {};
    }
    return {};
}

const char* category_name(FileCategory category) {
    switch (category) {
        case FileCategory::Compressed: return "compressed";
        case FileCategory::Documents:  return "documents";
        case FileCategory::Music:      return "music";
        case FileCategory::Programs:   return "programs";
        case FileCategory::Video:      return "video";
        case FileCategory::Other:      return "other";
    }
    return "other";
}

FileCategory category_from_name(std::string_view name) {
    if (name == "compressed") return FileCategory::Compressed;
    if (name == "documents")  return FileCategory::Documents;
    if (name == "music")      return FileCategory::Music;
    if (name == "programs")   return FileCategory::Programs;
    if (name == "video")      return FileCategory::Video;
    return FileCategory::Other;
}

bool category_is_named(std::string_view name) {
    for (FileCategory c : kAllCategories)
        if (name == category_name(c)) return true;
    return false;
}

std::string category_names_list() {
    // Alphabetical rather than kAllCategories order: this is read by a person
    // checking whether the word they typed is in the list.
    std::string out;
    for (FileCategory c : {FileCategory::Compressed, FileCategory::Documents,
                           FileCategory::Music, FileCategory::Other,
                           FileCategory::Programs, FileCategory::Video}) {
        if (!out.empty()) out += ", ";
        out += category_name(c);
    }
    return out;
}

// --- CategoryRules ----------------------------------------------------------

FileCategory CategoryRules::category_of(std::string_view filename) const {
    if (!m_extensions.empty()) {
        const std::string ext = extension_of(filename);
        if (!ext.empty()) {
            const auto it = m_extensions.find(ext);
            if (it != m_extensions.end()) return it->second;
        }
    }
    return siphon::category_of(filename);
}

std::string CategoryRules::category_dir(FileCategory category) const {
    const auto it = m_folders.find(category);
    if (it != m_folders.end()) return it->second;
    return siphon::category_dir(category);
}

void CategoryRules::set_folder(FileCategory category, std::string name) {
    m_folders[category] = std::move(name);
}

void CategoryRules::clear_folder(FileCategory category) { m_folders.erase(category); }

void CategoryRules::set_extension(std::string_view ext, FileCategory category) {
    auto key = normalise_extension(ext);
    if (key.empty()) return;
    m_extensions[std::move(key)] = category;
}

void CategoryRules::clear_extension(std::string_view ext) {
    const auto key = normalise_extension(ext);
    if (!key.empty()) m_extensions.erase(key);
}

std::map<FileCategory, std::string> CategoryRules::effective_folders() const {
    std::map<FileCategory, std::string> out;
    for (FileCategory c : kAllCategories) out[c] = category_dir(c);
    return out;
}

std::string CategoryRules::folder_problem(std::string_view name) {
    // Empty is legal and means "no folder for this kind" -- the download lands
    // in the base directory, which is what Other does by default and what
    // someone who wants everything sorted *except* documents is asking for.
    if (name.empty()) return {};

    if (name.find('\0') != std::string_view::npos)
        return "a folder name cannot contain a null byte";
    for (unsigned char c : name)
        if (c < 0x20 || c == 0x7f)
            return "a folder name cannot contain control characters";
    if (name.front() == '/')
        return std::format("\"{}\" is an absolute path; a folder name is relative "
                           "to the download directory", name);

    // Walk the components rather than searching for "..": a name like "a..b" is
    // perfectly fine and only a whole component of ".." escapes.
    size_t start = 0;
    while (start <= name.size()) {
        const auto slash = name.find('/', start);
        const auto part = name.substr(start, slash == std::string_view::npos
                                                 ? std::string_view::npos
                                                 : slash - start);
        if (part.empty())
            return std::format("\"{}\" has an empty path component", name);
        if (part == "." || part == "..")
            return std::format("\"{}\" contains \"{}\", which would put downloads "
                               "outside the download directory", name, part);
        if (part.size() > NAME_MAX)
            return std::format("\"{}\" has a component longer than {} bytes, which "
                               "no filesystem here will create", name, NAME_MAX);
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return {};
}

std::string CategoryRules::normalise_extension(std::string_view ext) {
    // A leading dot is how everyone writes an extension and how nobody stores
    // one, so accept both spellings rather than making the caller care.
    if (!ext.empty() && ext.front() == '.') ext.remove_prefix(1);
    if (ext.empty()) return {};
    // Anything with a separator in it is a path or a whole filename, not an
    // extension, and silently keeping the tail would map more than was asked.
    if (ext.find_first_of("/.?\\") != std::string_view::npos) return {};
    for (unsigned char c : ext)
        if (c < 0x20 || c == 0x7f) return {};

    std::string out(ext);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return out;
}

json CategoryRules::to_json() const {
    json folders = json::object();
    for (const auto& [category, name] : m_folders) folders[category_name(category)] = name;

    json extensions = json::object();
    for (const auto& [ext, category] : m_extensions) extensions[ext] = category_name(category);

    json j;
    j["folders"] = std::move(folders);
    j["extensions"] = std::move(extensions);
    return j;
}

bool CategoryRules::merge_json(const json& j, std::string& error) {
    // Validate against a copy and swap it in only once everything passed. Half a
    // config is worse than none: the client is told it failed while the daemon
    // is already filing downloads under names from a rejected request.
    CategoryRules next = *this;

    if (j.contains("folders")) {
        if (!j["folders"].is_object()) {
            error = "\"folders\" must be an object of category -> folder name";
            return false;
        }
        for (const auto& [name, value] : j["folders"].items()) {
            if (!category_is_named(name)) {
                error = std::format("no category named \"{}\" -- the categories are {}",
                                    name, category_names_list());
                return false;
            }
            const FileCategory category = category_from_name(name);
            if (value.is_null()) {
                next.clear_folder(category);
                continue;
            }
            if (!value.is_string()) {
                error = std::format("\"folders.{}\" must be a string, or null to "
                                    "restore the default", name);
                return false;
            }
            const auto folder = value.get<std::string>();
            if (auto why = folder_problem(folder); !why.empty()) {
                error = std::format("folders.{}: {}", name, why);
                return false;
            }
            next.set_folder(category, folder);
        }
    }

    if (j.contains("extensions")) {
        if (!j["extensions"].is_object()) {
            error = "\"extensions\" must be an object of extension -> category";
            return false;
        }
        for (const auto& [raw, value] : j["extensions"].items()) {
            const auto ext = normalise_extension(raw);
            if (ext.empty()) {
                error = std::format("\"{}\" is not a usable file extension", raw);
                return false;
            }
            if (value.is_null()) {
                next.clear_extension(ext);
                continue;
            }
            if (!value.is_string()) {
                error = std::format("\"extensions.{}\" must be a category name, or "
                                    "null to restore the default", raw);
                return false;
            }
            const auto category_text = value.get<std::string>();
            if (!category_is_named(category_text)) {
                error = std::format("no category named \"{}\" -- the categories are {}",
                                    category_text, category_names_list());
                return false;
            }
            next.set_extension(ext, category_from_name(category_text));
        }
    }

    *this = std::move(next);
    return true;
}

}  // namespace siphon
