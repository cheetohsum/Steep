// Headless test of the publication step shared by batch images and profiles.
#include "rtgui/exportfile.h"
#include "rtgui/batchrecovery.h"
#include "rtgui/batchselection.h"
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
    // The queue loader accepts a row only if its private PP3 still exists.
    // Simulate an interruption before compaction, a reordering checkpoint,
    // an unlink failure, and profiles shared by older queue files.
    {
        steep::BatchRecovery recovery;
        const auto pp = stem + ".pp3";
        const auto other = stem + "-next.pp3";
        encode(pp);
        encode(other);
        check(!recovery.commit(pp, 3) && !g_file_test(pp.c_str(), G_FILE_TEST_EXISTS)
              && readFile(other) == "new", "only published rows disappear before compaction");
        recovery.checkpoint(true);
        check(!recovery.commit(other, 2), "reorder checkpoint restarts compaction interval");
        check(recovery.commit(pp, 8), "unlink failure needs immediate checkpoint");
        recovery.checkpoint(false);
        encode(pp);
        check(recovery.commit(pp, 7), "retry a failed queue checkpoint");
        recovery.checkpoint(true);
        encode(pp);
        recovery.restored(pp);
        recovery.restored(pp);
        check(recovery.commit(pp, 4) && readFile(pp) == "new", "retain a shared recovery profile");
        recovery.checkpoint(true);
        check(recovery.commit(pp, 0) && !g_file_test(pp.c_str(), G_FILE_TEST_EXISTS),
              "retire last shared job and clear queue");
        std::size_t rows = 32;
        for (int left = 31; left >= 0; --left) {
            encode(pp);
            if (recovery.commit(pp, left)) {
                rows += left;
                recovery.checkpoint(true);
            }
        }
        check(rows == 63, "geometric queue checkpoints bound total rows written");
    }

    {
        using steep::BatchAction;
        using steep::changeBatchSelection;
        struct Row { bool processing; };
        Row writing{true}, running{true}, a{}, b{}, c{}, d{}, gone{};
        using Rows = std::vector<Row*>;
        Rows queue{&writing, &running, &a, &b, &c, &d};
        const Rows selection{&d, &writing, &b, &gone, &running, &a};
        changeBatchSelection(queue, selection, BatchAction::Head);
        check(queue == Rows{&writing, &running, &d, &b, &a, &c},
              "move to head in selection order after both pinned jobs");
        changeBatchSelection(queue, selection, BatchAction::Tail);
        check(queue == Rows{&writing, &running, &c, &d, &b, &a},
              "move to tail preserves other jobs and skips stale entries");
        const auto cancelled = changeBatchSelection(queue, Rows{&a, &a, &running, &c, &gone}, BatchAction::Cancel);
        check(cancelled == Rows{&a, &c} && queue == Rows{&writing, &running, &d, &b},
              "cancel once per live selected job in selection order");
        steep::BatchRecovery shared;
        shared.restored("shared.pp3");
        shared.restored("shared.pp3");
        shared.restored("shared.pp3");
        for (auto* row : cancelled) {
            check(row && !shared.release("shared.pp3"), "cancel retains a shared profile");
        }
        check(shared.release("shared.pp3"), "remaining job owns the last profile reference");
        changeBatchSelection(queue, Rows{&b}, BatchAction::Head);
        changeBatchSelection(queue, Rows{&writing}, BatchAction::Tail);
        check(queue == Rows{&writing, &running, &b, &d}, "row buttons preserve pinned entries");
        queue = {&a, &b, &c, &d};
        const Rows duplicate{&b, &d, &a, &b};
        changeBatchSelection(queue, duplicate, BatchAction::Head);
        check(queue == Rows{&b, &d, &a, &c}, "duplicate head selection uses first position");
        changeBatchSelection(queue, duplicate, BatchAction::Tail);
        check(queue == Rows{&c, &d, &a, &b}, "duplicate tail selection uses last position");
        std::vector<Row> jobs(10000);
        queue.clear();
        for (auto& job : jobs) {
            queue.push_back(&job);
        }
        const Rows all = queue;
        const auto removed = changeBatchSelection(queue, all, BatchAction::Cancel);
        check(queue.empty() && removed == all, "large queue cancellation retains original selection order");
    }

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
