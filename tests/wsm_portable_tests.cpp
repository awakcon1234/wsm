// Portable mode: the marker, the per-account SSH key copy inside the folder, and refusing
// storage outside the folder.
#include "wsm/paths.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/ssh_private_key.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL " << __LINE__ << ": " #cond "\n"; } } while (0)

namespace fs = std::filesystem;
using namespace wsm::runtime;

static std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

int main() {
    const fs::path base = fs::temp_directory_path() / ("wsm-portable-tests-" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(base, ec);
    const fs::path root = base / "WSM";
    const fs::path guest = root / "runtime" / "config" / "guest";
    fs::create_directories(guest);
    const fs::path key = guest / "id_ed25519";
    std::ofstream(key, std::ios::binary) << "test key one";

    // The test executable is not a portable copy, whatever this folder is.
    CHECK(wsm::core::portable_root_of_executable().empty());
    CHECK(!wsm::core::portable_mode());

    // Marker
    CHECK(!wsm::core::is_portable_root(root.string()));
    std::ofstream(root / wsm::core::kPortableMarker) << "portable\n";
    CHECK(wsm::core::is_portable_root(root.string()));
    CHECK(!wsm::core::is_portable_root(""));

    // Key: a locked per-account copy inside the folder; the folder's own key stays unlocked.
    const auto sid = current_user_sid();
    CHECK(sid.rfind("S-1-", 0) == 0);
    const fs::path expected = root / "cache" / "ssh" / fnv1a_hex(sid) / "id_ed25519";
    const std::string copy = ssh_private_key_path(root.string());
    CHECK(fs::path(copy) == expected);
    CHECK(read_text(expected) == "test key one");
    CHECK(dacl_protected(expected));
    CHECK(!dacl_protected(key));

    // A changed key refreshes the copy.
    fs::permissions(key, fs::perms::owner_write, fs::perm_options::add, ec);
    std::ofstream(key, std::ios::binary | std::ios::trunc) << "test key two";
    CHECK(ssh_private_key_path(root.string()) == copy);
    CHECK(read_text(expected) == "test key two");

    // A key an installed WSM locked to its account gets the folder's permissions back.
    CHECK(restrict_to_current_account(key));
    CHECK(dacl_protected(key));
    CHECK(ssh_private_key_path(root.string()) == copy);
    CHECK(!dacl_protected(key));

    // Installed mode is unchanged: the key itself, locked in place.
    fs::remove(root / wsm::core::kPortableMarker);
    CHECK(ssh_private_key_path(root.string()) == key.string());
    CHECK(dacl_protected(key));

    // Storage outside the folder is refused in portable mode (its junctions hold absolute paths).
    std::ofstream(root / wsm::core::kPortableMarker) << "portable\n";
    std::string error;
    CHECK(!select_runtime_storage(root, base / "Elsewhere" / "WSM-Runtime", error));
    CHECK(error.find("portable") != std::string::npos);
    CHECK(runtime_storage_path(root) == root / "runtime/reims-ctl");

    // FNV identity: stable, 16 hex digits.
    CHECK(fnv1a_hex("abc") == fnv1a_hex("abc"));
    CHECK(fnv1a_hex("abc") != fnv1a_hex("abd"));
    CHECK(fnv1a_hex("").size() == 16);

    fs::remove_all(base, ec);
    if (failures) { std::cerr << failures << " check(s) failed\n"; return 1; }
    std::cout << "Portable mode: all checks passed.\n";
    return 0;
}
