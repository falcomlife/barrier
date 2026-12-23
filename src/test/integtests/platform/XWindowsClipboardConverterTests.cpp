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

// this must come first because of the macros defined by X11
#include "test/global/gtest.h"

#include "platform/XWindowsClipboardFilesConverter.h"
#include "platform/XWindowsClipboardPNGConverter.h"
#include "barrier/ClipboardFiles.h"

class XWindowsClipboardConverterTests : public ::testing::Test {
protected:
    virtual void SetUp()
    {
        m_display = XOpenDisplay(NULL);
        ASSERT_TRUE(m_display != NULL);
    }

    virtual void TearDown()
    {
        if (m_display != NULL) {
            XCloseDisplay(m_display);
        }
    }

    Display* m_display;
};

namespace {

std::string
makeBitmap(int width, int height, int depth, const std::string& pixels)
{
    std::string bmp(40, '\0');
    bmp[0]  = 40;
    bmp[4]  = static_cast<char>(width);
    for (int i = 0; i < 4; ++i) {
        bmp[8 + i] = static_cast<char>(height >> (8 * i));
    }
    bmp[12] = 1;
    bmp[14] = static_cast<char>(depth);
    return bmp + pixels;
}

} // namespace

TEST_F(XWindowsClipboardConverterTests, png_roundTrip)
{
    XWindowsClipboardPNGConverter converter(m_display);
    // the width makes padding necessary
    const std::string pixels("bgrBGR\0\0" "123456\0\0", 16);

    std::string png = converter.fromIClipboard(makeBitmap(2, 2, 24, pixels));
    EXPECT_EQ("\x89PNG", png.substr(0, 4));
    std::string bmp = converter.toIClipboard(png);

    ASSERT_EQ(40u + 16, bmp.size());
    EXPECT_EQ(makeBitmap(2, 2, 24, "").substr(0, 20), bmp.substr(0, 20));
    EXPECT_EQ(pixels, bmp.substr(40));
}

TEST_F(XWindowsClipboardConverterTests, png_topDownWithUnusedByte)
{
    XWindowsClipboardPNGConverter converter(m_display);
    const std::string pixels("abc\0def\0", 8);

    std::string bmp = converter.toIClipboard(
                                converter.fromIClipboard(makeBitmap(1, -2, 32, pixels)));

    EXPECT_EQ(std::string("def\0abc\0", 8), bmp.substr(40));
}

TEST_F(XWindowsClipboardConverterTests, png_invalidData)
{
    XWindowsClipboardPNGConverter converter(m_display);

    EXPECT_EQ("", converter.toIClipboard("garbage"));
    EXPECT_EQ("", converter.fromIClipboard(""));
    EXPECT_EQ("", converter.fromIClipboard(makeBitmap(2, 2, 24, "too short")));
    EXPECT_EQ("", converter.fromIClipboard(makeBitmap(2, 2, 8, std::string(16, 'x'))));
    EXPECT_EQ("", converter.fromIClipboard(makeBitmap(0, 0, 24, "")));
}

TEST_F(XWindowsClipboardConverterTests, files_toX11)
{
    ClipboardFileList files;
    files.paths = { "/home/me/a b%.txt", "/\xe6\x96\x87" };
    XWindowsClipboardFilesConverter gnome(m_display, XWindowsClipboardFilesConverter::kGnomeCopiedFiles);
    XWindowsClipboardFilesConverter uris(m_display, XWindowsClipboardFilesConverter::kUriList);

    EXPECT_EQ("copy\nfile:///home/me/a%20b%25.txt\nfile:///%E6%96%87",
              gnome.fromIClipboard(files.serialize()));
    EXPECT_EQ("file:///home/me/a%20b%25.txt\r\nfile:///%E6%96%87\r\n",
              uris.fromIClipboard(files.serialize()));
}

TEST_F(XWindowsClipboardConverterTests, files_fromX11)
{
    XWindowsClipboardFilesConverter converter(m_display, XWindowsClipboardFilesConverter::kUriList);
    std::vector<std::string> expected = { "/a b", "/c", "/\xe6\x96\x87" };

    EXPECT_EQ(expected, ClipboardFileList::parse(converter.toIClipboard(
              "# comment\r\nfile:///a%20b\r\nfile://localhost/c\r\nfile:///%e6%96%87\r\n")).paths);
    EXPECT_EQ(expected, ClipboardFileList::parse(converter.toIClipboard(
              "cut\nfile:///a%20b\nfile:/c\nfile:///%E6%96%87")).paths);
}

TEST_F(XWindowsClipboardConverterTests, files_notLocal)
{
    XWindowsClipboardFilesConverter converter(m_display, XWindowsClipboardFilesConverter::kUriList);

    EXPECT_EQ("", converter.toIClipboard("http://example.com/file\r\n"));
    EXPECT_EQ("", converter.toIClipboard("file://server/share\r\n"));
    EXPECT_EQ("", converter.toIClipboard("file:///bad%2\r\n"));
    EXPECT_EQ("", converter.toIClipboard("file:///null%00\r\n"));
    EXPECT_EQ("", converter.toIClipboard(""));
}
