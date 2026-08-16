#pragma once
// What kind of file this is, by extension.
//
// In core rather than in the GUI because two things need the same answer and
// they must not disagree: the window groups the list by category, and the engine
// puts the file in the matching folder. A second copy of this table in the GUI
// would drift the first time anyone added an extension to one of them, and the
// symptom -- a download filed under Video but listed under Programs -- would
// look like a bug in neither.

#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace siphon {

enum class FileCategory {
    Other = 0,
    Compressed,
    Documents,
    Music,
    Programs,
    Video,
};

// Every category, Other last: it is the fallback rather than a kind of file, and
// anything that draws a list of them wants it in that position.
inline constexpr FileCategory kAllCategories[] = {
    FileCategory::Compressed, FileCategory::Documents, FileCategory::Music,
    FileCategory::Programs,   FileCategory::Video,     FileCategory::Other,
};

// By extension only. Deliberately not by sniffing content: the decision has to
// be made before the first byte arrives, because it decides where the file is
// preallocated.
FileCategory category_of(std::string_view filename);

// The folder name, or empty for Other -- which means "the base directory", not
// a folder called Other. A directory full of one-file folders is worse than no
// sorting at all.
std::string category_dir(FileCategory category);

// For the wire and for config files. Stable strings; never localise these.
const char* category_name(FileCategory category);
FileCategory category_from_name(std::string_view name);
// Unlike category_from_name, which answers Other for anything it does not know,
// this says whether it knew. `config` needs the difference: a client that asked
// for a category called "vidoe" must be told, not quietly given Other.
bool category_is_named(std::string_view name);
// "compressed, documents, music, other, programs, video", for an error message
// that has to list them.
std::string category_names_list();

// The two things about the built-in table a user is entitled to disagree with:
// what a category's folder is called, and which category an extension belongs
// to. Both are overrides layered over the compiled-in answer rather than
// replacements for it, so a rule about `.deb` does not oblige anyone to restate
// the other sixty extensions.
//
// This is a value type and every client holds one. The daemon's copy is the
// authority -- it is the half that actually creates the directory -- and it
// hands the same rules back on the wire so the sidebar in a window and the
// folder on disk cannot disagree.
class CategoryRules {
public:
    // Overrides first, then the built-in table.
    FileCategory category_of(std::string_view filename) const;
    std::string category_dir(FileCategory category) const;

    // A folder set to "" is a deliberate "leave this kind loose in the base
    // directory", which is not the same as clearing the override and is why
    // clear_folder exists separately.
    void set_folder(FileCategory category, std::string name);
    void clear_folder(FileCategory category);
    // `ext` is normalised; a key that normalises to nothing is ignored.
    void set_extension(std::string_view ext, FileCategory category);
    void clear_extension(std::string_view ext);

    bool empty() const { return m_folders.empty() && m_extensions.empty(); }

    // Only the overrides. The base table is compiled into every client that
    // links core, so putting it on the wire would be sending a peer what it
    // already has -- and would make adding an extension to the table a protocol
    // change.
    const std::map<FileCategory, std::string>& folders() const { return m_folders; }
    const std::map<std::string, FileCategory>& extensions() const { return m_extensions; }

    // The name of every category with the defaults filled in. Six entries, and
    // it is what a settings dialog draws.
    std::map<FileCategory, std::string> effective_folders() const;

    // Why `name` cannot be a folder, or empty when it can.
    //
    // Checked rather than sanitised. A folder name is a path this daemon will
    // create and then write downloads into, so `../../.config/systemd/user` has
    // to be refused -- and refused visibly, because a silently corrected setting
    // does something the user did not ask for and gets discovered much later.
    // Several components are allowed (`Media/Video` is a reasonable want); only
    // the ones that escape are not.
    static std::string folder_problem(std::string_view name);

    // Lowercased, a leading dot dropped. Empty when it could not be one -- a
    // key with a separator in it is a path, not an extension.
    static std::string normalise_extension(std::string_view ext);

    // Overrides only, both directions. The reply carries the same shape the
    // request does so a client can read one and send it back.
    nlohmann::json to_json() const;
    // Merge semantics, because the alternative is that changing one folder name
    // means restating every other setting and losing whatever a second client
    // set in between. A null value clears an override; for a folder, "" is a
    // value in its own right.
    //
    // Returns false with `error` set on anything it will not accept, having
    // changed nothing: a config half-applied is worse than one refused.
    bool merge_json(const nlohmann::json& j, std::string& error);

private:
    std::map<FileCategory, std::string> m_folders;
    std::map<std::string, FileCategory> m_extensions;
};

}  // namespace siphon
