// Headless test of the publication step shared by batch images and profiles.
#include "rtgui/exportfile.h"
#include "rtengine/aimaskstorage.h"

#include <cstdio>
#include <stdexcept>

using steep::ExportPolicy;
using steep::writeExport;

namespace {
int failures = 0;
void check(bool ok, const char* test)
{
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", test);
    failures += !ok;
}

std::string readFile(const std::string& path)
{
    char* data = nullptr;
    gsize length = 0;
    if (!g_file_get_contents(path.c_str(), &data, &length, nullptr)) {
        return {};
    }
    std::string result(data, length);
    g_free(data);
    return result;
}
}

int main()
{
    auto dir = g_dir_make_tmp("steep-export-XXXXXX", nullptr);
    if (!dir) {
        return 1;
    }
    const auto stem = std::string(dir) + G_DIR_SEPARATOR_S + u8"caf\u00e9 & sky";
    const auto target = stem + ".jpg";
    const auto first = stem + "-1.jpg";
    const auto replace = ExportPolicy::ReplaceOrNumber;
    auto encode = [](const std::string& tmp) {
        return g_file_set_contents(tmp.c_str(), "new", -1, nullptr);
    };
    g_file_set_contents(target.c_str(), "old", -1, nullptr);
    const auto failed = writeExport(target, replace, [&](const std::string& tmp) {
        check(readFile(target) == "old", "original remains readable throughout encode");
        g_file_set_contents(tmp.c_str(), "partial", -1, nullptr);
        return false;
    });
    check(failed.empty() && readFile(target) == "old", "partial write failure");
    check(writeExport(target, replace, [](const std::string&) { return true; }).empty()
          && readFile(target) == "old", "empty output rejected");
    try {
        writeExport(target, replace, [](const std::string&) -> bool { throw std::runtime_error("encoder"); });
        check(false, "exception propagated");
    } catch (const std::runtime_error&) {
        check(readFile(target) == "old", "exception preserves original");
    }
    int calls = 0;
    const auto numbered = writeExport(target, ExportPolicy::Unique, [&](const std::string& tmp) {
        ++calls;
        g_file_set_contents(first.c_str(), "other", -1, nullptr);
        return encode(tmp);
    });
    check(calls == 1 && numbered == stem + "-2.jpg" && readFile(target) == "old"
          && readFile(first) == "other" && readFile(numbered) == "new", "collision during encode, no re-encode");
#ifdef _WIN32
    auto name = g_utf8_to_utf16(target.c_str(), -1, nullptr, nullptr, nullptr);
    auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_free(name);
    check(handle != INVALID_HANDLE_VALUE, "open locked test file");
    const auto locked = writeExport(target, replace, encode);
    check(locked == stem + "-3.jpg" && readFile(locked) == "new", "locked target uses free name");
    check(writeExport(target, ExportPolicy::Replace, encode).empty(), "sidecar never silently renamed");
    CloseHandle(handle);
    check(readFile(target) == "old", "locked file unchanged");
#endif
    check(writeExport(target, replace, encode) == target && readFile(target) == "new", "replace with Unicode name");
    for (int i = 1; i < 100; ++i) {
        g_file_set_contents((stem + "-" + std::to_string(i) + ".jpg").c_str(), "keep", -1, nullptr);
    }
    check(writeExport(target, ExportPolicy::Unique, encode).empty()
          && readFile(stem + "-99.jpg") == "keep", "numbered names exhausted safely");
    for (int i = 1; i < 100; ++i) {
        g_remove((stem + "-" + std::to_string(i) + ".jpg").c_str());
    }
    check(writeExport(target, ExportPolicy::Create, encode).empty() && readFile(target) == "new",
          "Save As collision never overwrites an unconfirmed file");
    g_remove(target.c_str());
    using namespace steep::maskstorage;
    const auto mask = stem + "." + std::string(32, 'a') + ".aim";
    const auto stale = stem + "." + std::string(32, 'b') + ".aim";
    const auto unknown = stem + "." + std::string(32, 'c') + ".aim";
    const auto partial = mask + ".tmp";
    const auto sidecar = stem + ".pp3";
    for (const auto& path : {unknown, partial, sidecar}) {
        g_file_set_contents(path.c_str(), "keep", -1, nullptr);
    }
    const auto put = [](const std::string& path, std::uint32_t v) {
        std::string bytes(700000, 0);
        std::memcpy(&bytes[0], "SAIM", 4);
        std::memcpy(&bytes[4], &v, 4);
        g_file_set_contents(path.c_str(), bytes.data(), bytes.size(), nullptr);
    };
    put(mask, version);
    put(stale, version - 1);
    check(setLimit(dir, 1) && limitMiB(dir) == 1, "mask budget round trip");
    check(maintain(dir, Action::Inspect) == 1400000, "count only generated masks");
    check(maintain(dir, Action::Prune) == 700000 && !g_file_test(stale.c_str(), G_FILE_TEST_EXISTS),
          "retire earlier version first");
    {
        InUse pinned(mask);
        put(stale, version);
        check(maintain(dir, Action::Prune) == 700000 && maintain(dir, Action::Clear) == 700000,
              "budget and clear preserve active files");
    }
    check(maintain(dir, Action::Clear) == 0, "released generated mask can be cleared");
    for (const auto& path : {unknown, partial, sidecar}) {
        check(readFile(path) == "keep", "unrelated, interrupted and profile files retained");
        g_remove(path.c_str());
    }
    g_remove(limitPath(dir).c_str());
    check(g_rmdir(dir) == 0, "no orphan temporary files");
    g_free(dir);
    return failures ? 1 : 0;
}
