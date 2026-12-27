// SPDX-License-Identifier: GPL-3.0-or-later
// Headless regression for the global search cache/PP3 fast path.
#include "rtgui/sidecarscan.h"

#include <iostream>
#include <stdexcept>

namespace {
using imagescan::detail::GeneralValues;

#define check(x) verify((x), __LINE__)
void verify(bool ok, int line)
{
    if (!ok) {
        throw std::runtime_error("Sidecar scan mismatch at line " + std::to_string(line));
    }
}

struct Fixture {
    std::string dir;
    Glib::ustring path;

    Fixture()
    {
        gchar* name = g_dir_make_tmp("steep-pp3-XXXXXX", nullptr);
        check(name != nullptr);
        dir = name;
        g_free(name);
        path = Glib::build_filename(dir, "test-\xc3\xa9.raw.pp3");
    }

    ~Fixture()
    {
        g_remove(path.c_str());
        g_rmdir(dir.c_str());
    }

    void compare(const std::string& content)
    {
        check(g_file_set_contents(path.c_str(), content.data(), content.size(), nullptr));
        GeneralValues reference, actual;
        bool ended = false;
        const bool found = imagescan::detail::scanGeneralSection(
            content.c_str(), content.size(), reference, ended);
        check(imagescan::detail::readGeneral(path, actual) == found);
        check(actual.rank == reference.rank && actual.rating == reference.rating
            && actual.colorLabel == reference.colorLabel && actual.pickLabel == reference.pickLabel
            && actual.supported == reference.supported);
    }
};
} // namespace

int main()
{
    Fixture fixture;
    GeneralValues missing;
    check(!imagescan::detail::readGeneral(fixture.path, missing));
    fixture.compare("");
    fixture.compare("[Version]\nRank=3\n[Tools]\nNote=[General]");
    fixture.compare("[General]\rRank=1\rRank=5\rPickLabel=-1");
    const std::string general = "[General]\r\nRank=3\r\nRating=4\r\nColorLabel=2\r\nPickLabel=-1\r\nSupported=false\r\n";
    const std::string masks = "[Masks]\r\nRank=5\r\nMask=" + std::string(1024 * 1024, '0');
    fixture.compare("[Version]\nVersion=500\n" + general + masks);
    GeneralValues values;
    check(imagescan::detail::readGeneral(fixture.path, values));
    check(values.rank == 3 && values.rating == 4 && values.colorLabel == 2
        && values.pickLabel == -1 && values.supported == 0);
    fixture.compare("[Other]\nMask=" + std::string(8192, 'a') + "\n" + general);
    fixture.compare(general + "Field=" + std::string(65536, 'x') + "\nRank=2\n[Other]\n");
    for (int length = 4000; length <= 4110; ++length) {
        fixture.compare(std::string(length, ' ') + "\n" + general + "[Other]\nPickLabel=1\n");
    }

    imagescan::FolderSidecars index;
    check(index.mayHave("not-yet-listed.jpg"));
    index.stamp = 123;
    check(!index.mayHave("no-sidecar.jpg"));
    index.add("test-\xc3\x89.raw.PP3");
    index.add("mountain.nef.pp3");
    check(index.mayHave(Glib::build_filename(fixture.dir, "test-\xc3\xa9.raw")));
    check(index.mayHave("folder/test-e\xcc\x81.raw"));
    check(index.mayHave("mountain.NEF"));
    check(!index.mayHave("mountain.jpg"));
    check(!index.mayHave("mountain.nef.pp3"));
    index.stamp = 0;
    check(index.mayHave("unverified.jpg"));
    std::cout << "PP3 prefix, fallback, split keys, CRLF, cache flags and Unicode sidecar names passed\n";
}
