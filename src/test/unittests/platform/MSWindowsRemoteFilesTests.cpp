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

#include "platform/MSWindowsRemoteFiles.h"
#include "io/filesystem.h"

#include "test/global/gtest.h"

#include <ole2.h>
#include <ShlObj.h>

#include <chrono>
#include <fstream>
#include <thread>

namespace fs = barrier::fs;

class MSWindowsRemoteFilesTests : public ::testing::Test {
protected:
    virtual void SetUp()
    {
        OleInitialize(NULL);

        ClipboardFileEntry directory;
        directory.flags = ClipboardFileEntry::kDirectory;
        directory.path = "directory";
        ClipboardFileEntry file;
        file.size = 10;
        file.modified = 1;
        file.path = "directory/what?";
        m_files = std::make_shared<RemoteClipboardFiles>(1, ClipboardFileEntries({ directory, file }),
                                [this]() { m_started = true; }, [this]() { m_stopped = true; });
        m_object = MSWindowsRemoteFiles::createDataObject(m_files, { { CF_DIB, "bitmap" } });
        m_path = fs::temp_directory_path() / ("barrier-test-" + std::to_string(
                                std::chrono::system_clock::now().time_since_epoch().count()));
    }

    virtual void TearDown()
    {
        m_object->Release();
        std::error_code error;
        fs::remove(m_path, error);
        OleUninitialize();
    }

    HRESULT getData(UINT format, LONG index, DWORD tymed, STGMEDIUM& medium)
    {
        FORMATETC etc = { static_cast<CLIPFORMAT>(format), NULL, DVASPECT_CONTENT, index, tymed };
        return m_object->GetData(&etc, &medium);
    }

    // simulate the arrival of data
    void receive(const std::string& data)
    {
        std::ofstream stream;
        barrier::open_utf8_path(stream, m_path, std::ios::out | std::ios::binary | std::ios::app);
        stream << data;
        stream.close();
        m_received += data.size();
        m_files->setReceived(1, m_received, m_path);
    }

    std::shared_ptr<RemoteClipboardFiles> m_files;
    IDataObject* m_object = NULL;
    fs::path m_path;
    size_t m_received = 0;
    bool m_started = false;
    bool m_stopped = false;
};

TEST_F(MSWindowsRemoteFilesTests, descriptor_doesNotStartTransfer)
{
    STGMEDIUM medium;
    ASSERT_EQ(S_OK, getData(RegisterClipboardFormat(CFSTR_FILEDESCRIPTORW), -1, TYMED_HGLOBAL, medium));

    const FILEGROUPDESCRIPTORW* group =
        static_cast<const FILEGROUPDESCRIPTORW*>(GlobalLock(medium.hGlobal));
    ASSERT_EQ(2u, group->cItems);
    EXPECT_STREQ(L"directory", group->fgd[0].cFileName);
    EXPECT_EQ(static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY), group->fgd[0].dwFileAttributes);
    EXPECT_STREQ(L"directory\\what_", group->fgd[1].cFileName);
    EXPECT_EQ(10u, group->fgd[1].nFileSizeLow);
    SYSTEMTIME time;
    FileTimeToSystemTime(&group->fgd[1].ftLastWriteTime, &time);
    EXPECT_EQ(1970, time.wYear);
    EXPECT_EQ(1, time.wSecond);
    GlobalUnlock(medium.hGlobal);
    ReleaseStgMedium(&medium);
    EXPECT_FALSE(m_started);
}

TEST_F(MSWindowsRemoteFilesTests, contents_canBeReadWhileArriving)
{
    STGMEDIUM medium;
    ASSERT_EQ(S_OK, getData(RegisterClipboardFormat(CFSTR_FILECONTENTS), 1, TYMED_ISTREAM, medium));
    EXPECT_TRUE(m_started);

    std::thread network([this]() {
        for (const char* data : { "abc", "defg", "hij" }) {
            Sleep(30);
            receive(data);
        }
        m_files->setFinished(ClipboardFileList());
    });
    std::string content;
    char buffer[4];
    ULONG size;
    while (medium.pstm->Read(buffer, sizeof(buffer), &size) == S_OK) {
        content.append(buffer, size);
    }
    network.join();
    ReleaseStgMedium(&medium);

    EXPECT_EQ("abcdefghij", content);
}

TEST_F(MSWindowsRemoteFilesTests, contents_failsIfTransferFails)
{
    STGMEDIUM medium;
    ASSERT_EQ(S_OK, getData(RegisterClipboardFormat(CFSTR_FILECONTENTS), 1, TYMED_ISTREAM, medium));

    receive("abc");
    std::thread network([this]() {
        Sleep(30);
        m_files->setFailed();
    });
    char buffer[10];
    ULONG size;
    EXPECT_EQ(S_OK, medium.pstm->Read(buffer, sizeof(buffer), &size));
    EXPECT_EQ(3u, size);
    EXPECT_TRUE(FAILED(medium.pstm->Read(buffer, sizeof(buffer), &size)));
    network.join();
    ReleaseStgMedium(&medium);
}

TEST_F(MSWindowsRemoteFilesTests, contents_invalidIndex)
{
    STGMEDIUM medium;
    const UINT format = RegisterClipboardFormat(CFSTR_FILECONTENTS);
    EXPECT_TRUE(FAILED(getData(format, 0, TYMED_ISTREAM, medium)));
    EXPECT_TRUE(FAILED(getData(format, 2, TYMED_ISTREAM, medium)));
    EXPECT_TRUE(FAILED(getData(format, -1, TYMED_ISTREAM, medium)));
    EXPECT_FALSE(m_started);
}

TEST_F(MSWindowsRemoteFilesTests, cancel_stopsTransfer)
{
    STGMEDIUM medium;
    ASSERT_EQ(S_OK, getData(RegisterClipboardFormat(CFSTR_FILECONTENTS), 1, TYMED_ISTREAM, medium));
    ReleaseStgMedium(&medium);

    IDataObjectAsyncCapability* async = NULL;
    ASSERT_EQ(S_OK, m_object->QueryInterface(__uuidof(IDataObjectAsyncCapability),
                                             reinterpret_cast<void**>(&async)));
    async->StartOperation(NULL);
    async->EndOperation(HRESULT_FROM_WIN32(ERROR_CANCELLED), NULL, DROPEFFECT_NONE);
    async->Release();

    EXPECT_TRUE(m_stopped);
    EXPECT_EQ(RemoteClipboardFiles::kIdle, m_files->getState());
}

TEST_F(MSWindowsRemoteFilesTests, otherFormats)
{
    STGMEDIUM medium;
    ASSERT_EQ(S_OK, getData(CF_DIB, -1, TYMED_HGLOBAL, medium));
    EXPECT_EQ("bitmap", std::string(static_cast<const char*>(GlobalLock(medium.hGlobal)), 6));
    GlobalUnlock(medium.hGlobal);
    ReleaseStgMedium(&medium);

    EXPECT_TRUE(FAILED(getData(CF_UNICODETEXT, -1, TYMED_HGLOBAL, medium)));
}
