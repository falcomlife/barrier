/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 *
 * This package is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "barrier/ClipboardFiles.h"

#include "test/global/gtest.h"

#include <stdexcept>

namespace {

std::string
serializeEntry(const std::string& path)
{
    ClipboardFileEntry entry;
    entry.path = path;
    return serializeClipboardFileEntries({ entry });
}

} // namespace

TEST(ClipboardFilesTests, list_roundTrip)
{
    ClipboardFileList list;
    list.revision = "42";
    list.paths = { "/home/me/a b.txt", "/home/me/new\nline" };

    ClipboardFileList parsed = ClipboardFileList::parse(list.serialize());

    EXPECT_EQ("42", parsed.revision);
    EXPECT_EQ(list.paths, parsed.paths);
    EXPECT_EQ(0u, parsed.remoteID);
}

TEST(ClipboardFilesTests, list_remoteRoundTrip)
{
    ClipboardFileList list;
    list.remoteID = 4000000000u;

    ClipboardFileList parsed = ClipboardFileList::parse(list.serialize());

    EXPECT_EQ(4000000000u, parsed.remoteID);
    EXPECT_TRUE(parsed.paths.empty());
}

TEST(ClipboardFilesTests, list_parseGarbage)
{
    EXPECT_TRUE(ClipboardFileList::parse("").paths.empty());
    EXPECT_TRUE(ClipboardFileList::parse("/etc/passwd").paths.empty());
}

TEST(ClipboardFilesTests, entries_roundTrip)
{
    ClipboardFileEntry directory;
    directory.flags = ClipboardFileEntry::kDirectory;
    directory.modified = -5;
    directory.path = "directory";
    ClipboardFileEntry file;
    file.flags = ClipboardFileEntry::kExecutable;
    file.size = 0x123456789abcull;
    file.modified = 1234567890;
    file.path = "directory/file";

    ClipboardFileEntries entries = parseClipboardFileEntries(
                                serializeClipboardFileEntries({ directory, file }));

    ASSERT_EQ(2u, entries.size());
    EXPECT_TRUE(entries[0].isDirectory());
    EXPECT_TRUE(entries[0].isTopLevel());
    EXPECT_EQ(-5, entries[0].modified);
    EXPECT_EQ("directory", entries[0].path);
    EXPECT_FALSE(entries[1].isDirectory());
    EXPECT_FALSE(entries[1].isTopLevel());
    EXPECT_EQ(ClipboardFileEntry::kExecutable, entries[1].flags);
    EXPECT_EQ(0x123456789abcull, entries[1].size);
    EXPECT_EQ(1234567890, entries[1].modified);
    EXPECT_EQ("directory/file", entries[1].path);
}

TEST(ClipboardFilesTests, entries_rejectPathsThatLeadElsewhere)
{
    EXPECT_NO_THROW(parseClipboardFileEntries(serializeEntry("a/..b/c..")));

    for (const char* path : { "", "..", ".", "/etc/passwd", "../a", "a/../../b", "a/..", "a//b", "a/" }) {
        EXPECT_THROW(parseClipboardFileEntries(serializeEntry(path)), std::runtime_error) << path;
    }
    EXPECT_THROW(parseClipboardFileEntries(serializeEntry(std::string("a\0b", 3))), std::runtime_error);
}

TEST(ClipboardFilesTests, entries_rejectTruncatedData)
{
    std::string data = serializeEntry("file");
    for (size_t size = 1; size < data.size(); ++size) {
        EXPECT_THROW(parseClipboardFileEntries(data.substr(0, size)), std::runtime_error);
    }
}

TEST(ClipboardFilesTests, makeWindowsFileName)
{
    EXPECT_EQ("normal file.txt", makeWindowsFileName("normal file.txt"));
    EXPECT_EQ("a_b_c_d_.txt", makeWindowsFileName("a:b\\c*d?.txt"));
    EXPECT_EQ("C_", makeWindowsFileName("C:"));
    EXPECT_EQ("dot_", makeWindowsFileName("dot."));
    EXPECT_EQ("space_", makeWindowsFileName("space "));
    EXPECT_EQ("_aux", makeWindowsFileName("aux"));
    EXPECT_EQ("_nul.tar.gz", makeWindowsFileName("nul.tar.gz"));
    EXPECT_EQ("_COM1.txt", makeWindowsFileName("COM1.txt"));
    EXPECT_EQ("COM0", makeWindowsFileName("COM0"));
    EXPECT_EQ("auxiliary", makeWindowsFileName("auxiliary"));
    EXPECT_EQ(".bashrc", makeWindowsFileName(".bashrc"));
}

TEST(ClipboardFilesTests, makeNumberedFileName)
{
    EXPECT_EQ("file (2).txt", makeNumberedFileName("file.txt", 2));
    EXPECT_EQ("file (3)", makeNumberedFileName("file", 3));
    EXPECT_EQ(".bashrc (2)", makeNumberedFileName(".bashrc", 2));
}

TEST(ClipboardFilesTests, remoteFiles_canOnlyBeFoundWhileTheyExist)
{
    auto files = std::make_shared<RemoteClipboardFiles>(7, ClipboardFileEntries(), nullptr, nullptr);
    RemoteClipboardFiles::add(files);
    EXPECT_EQ(files, RemoteClipboardFiles::find(7));

    files.reset();
    EXPECT_EQ(nullptr, RemoteClipboardFiles::find(7));
}

TEST(ClipboardFilesTests, remoteFiles_failAfterDisconnect)
{
    int started = 0;
    RemoteClipboardFiles files(8, ClipboardFileEntries(), [&started]() { ++started; }, nullptr);

    files.disconnect();
    files.start();

    EXPECT_EQ(0, started);
    EXPECT_EQ(RemoteClipboardFiles::kFailed, files.getState());
}
