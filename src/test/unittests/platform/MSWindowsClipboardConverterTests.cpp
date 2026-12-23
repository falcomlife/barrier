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

#include "platform/MSWindowsClipboardBitmapConverter.h"
#include "platform/MSWindowsClipboardFilesConverter.h"
#include "barrier/ClipboardFiles.h"

#include "test/global/gtest.h"

#include <cstring>

TEST(MSWindowsClipboardFilesConverterTests, roundTrip)
{
    MSWindowsClipboardFilesConverter converter;
    ClipboardFileList files;
    files.paths = { "C:\\directory\\a b.txt", "D:\\\xe6\x96\x87\xe4\xbb\xb6" };

    HANDLE data = converter.fromIClipboard(files.serialize());
    ASSERT_TRUE(data != NULL);
    ClipboardFileList result = ClipboardFileList::parse(converter.toIClipboard(data));
    GlobalFree(data);

    EXPECT_EQ(files.paths, result.paths);
    EXPECT_FALSE(result.revision.empty());
}

TEST(MSWindowsClipboardFilesConverterTests, nothingToConvert)
{
    MSWindowsClipboardFilesConverter converter;
    ClipboardFileList files;
    files.remoteID = 5;

    EXPECT_TRUE(converter.fromIClipboard("") == NULL);
    EXPECT_TRUE(converter.fromIClipboard(files.serialize()) == NULL);
}

TEST(MSWindowsClipboardBitmapConverterTests, topDownBitmap)
{
    // 1x2 pixels with 16 bits each, stored from top to bottom
    BITMAPINFOHEADER header;
    ZeroMemory(&header, sizeof(header));
    header.biSize        = sizeof(header);
    header.biWidth       = 1;
    header.biHeight      = -2;
    header.biPlanes      = 1;
    header.biBitCount    = 16;
    header.biCompression = BI_RGB;
    const WORD pixels[4] = { 0x7c00, 0, 0x001f, 0 }; // red, padding, blue, padding
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, sizeof(header) + sizeof(pixels));
    char* dst = static_cast<char*>(GlobalLock(data));
    std::memcpy(dst, &header, sizeof(header));
    std::memcpy(dst + sizeof(header), pixels, sizeof(pixels));
    GlobalUnlock(data);

    MSWindowsClipboardBitmapConverter converter;
    std::string result = converter.toIClipboard(data);
    GlobalFree(data);

    ASSERT_EQ(sizeof(header) + 8, result.size());
    std::memcpy(&header, result.data(), sizeof(header));
    EXPECT_EQ(2, header.biHeight);
    EXPECT_EQ(32, header.biBitCount);
    // the bottom row comes first now, the order of colors is blue, green, red
    EXPECT_EQ(std::string("\xff\x00\x00", 3), result.substr(sizeof(header), 3));
    EXPECT_EQ(std::string("\x00\x00\xff", 3), result.substr(sizeof(header) + 4, 3));
}
