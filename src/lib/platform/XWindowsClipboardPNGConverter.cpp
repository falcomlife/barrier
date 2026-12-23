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

#include "platform/XWindowsClipboardPNGConverter.h"

#include "base/Log.h"

#include <png.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

// size of BITMAPINFOHEADER, the pixels follow right behind it
const size_t kHeaderSize = 40;

// don't bother with images that are larger than this (in bytes)
const std::uint64_t kMaxImageSize = 1024 * 1024 * 1024;

// BMP is little-endian
std::uint32_t
readLE(const std::string& data, size_t offset, int numBytes)
{
    std::uint32_t value = 0;
    for (int i = numBytes - 1; i >= 0; --i) {
        value = (value << 8) | static_cast<unsigned char>(data[offset + i]);
    }
    return value;
}

void
appendLE(std::string& data, std::uint32_t value, int numBytes)
{
    for (int i = 0; i < numBytes; ++i) {
        data += static_cast<char>((value >> (8 * i)) & 0xff);
    }
}

// size of a row of pixels, which is always a multiple of 4 bytes
std::uint64_t
getStride(std::uint32_t width, std::uint32_t bitsPerPixel)
{
    return (static_cast<std::uint64_t>(width) * bitsPerPixel + 31) / 32 * 4;
}

} // namespace

//
// XWindowsClipboardPNGConverter
//

XWindowsClipboardPNGConverter::XWindowsClipboardPNGConverter(
                Display* display) :
    m_atom(XInternAtom(display, "image/png", False))
{
    // do nothing
}

XWindowsClipboardPNGConverter::~XWindowsClipboardPNGConverter()
{
    // do nothing
}

IClipboard::EFormat
XWindowsClipboardPNGConverter::getFormat() const
{
    return IClipboard::kBitmap;
}

Atom
XWindowsClipboardPNGConverter::getAtom() const
{
    return m_atom;
}

int
XWindowsClipboardPNGConverter::getDataSize() const
{
    return 8;
}

std::string XWindowsClipboardPNGConverter::fromIClipboard(const std::string& bmp) const
{
    if (bmp.size() < kHeaderSize) {
        return {};
    }

    const std::uint32_t width = readLE(bmp, 4, 4);
    // rows are stored from bottom to top unless the height is negative
    const std::int64_t height = static_cast<std::int32_t>(readLE(bmp, 8, 4));
    const std::uint32_t rows = static_cast<std::uint32_t>(std::abs(height));
    const std::uint32_t depth = readLE(bmp, 14, 2);
    const std::uint32_t compression = readLE(bmp, 16, 4);
    if (width == 0 || rows == 0 || (depth != 24 && depth != 32) || compression != 0) {
        LOG((CLOG_WARN "unsupported bitmap: %ux%u depth=%u compression=%u", width, rows, depth, compression));
        return {};
    }

    const std::uint64_t stride = getStride(width, depth);
    if (stride > kMaxImageSize / rows || bmp.size() - kHeaderSize < stride * rows) {
        LOG((CLOG_WARN "invalid bitmap: %ux%u depth=%u size=%u", width, rows, depth, (unsigned)bmp.size()));
        return {};
    }

    // the 4th byte of each pixel has no defined meaning, in particular it's
    // often 0 for images without transparency.
    std::vector<png_byte> pixels(static_cast<size_t>(width) * rows * 3);
    png_byte* dst = pixels.data();
    for (std::uint32_t y = 0; y < rows; ++y) {
        const size_t row = (height < 0) ? y : rows - 1 - y;
        const char* src = bmp.data() + kHeaderSize + row * static_cast<size_t>(stride);
        if (depth == 24) {
            std::memcpy(dst, src, static_cast<size_t>(width) * 3);
            dst += static_cast<size_t>(width) * 3;
        }
        else {
            for (std::uint32_t x = 0; x < width; ++x) {
                *dst++ = src[4 * x];
                *dst++ = src[4 * x + 1];
                *dst++ = src[4 * x + 2];
            }
        }
    }

    png_image image;
    std::memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    image.width   = width;
    image.height  = rows;
    image.format  = PNG_FORMAT_BGR;
    // someone's waiting for the image, that's more important than its size
    image.flags   = PNG_IMAGE_FLAG_FAST;

    png_alloc_size_t size = PNG_IMAGE_PNG_SIZE_MAX(image);
    std::string png(size, '\0');
    if (!png_image_write_to_memory(&image, &png[0], &size, 0, pixels.data(), 0, NULL)) {
        LOG((CLOG_WARN "failed to create png: %s", image.message));
        return {};
    }
    png.resize(size);
    return png;
}

std::string XWindowsClipboardPNGConverter::toIClipboard(const std::string& png) const
{
    png_image image;
    std::memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, png.data(), png.size())) {
        LOG((CLOG_WARN "failed to read png: %s", image.message));
        return {};
    }
    image.format = PNG_FORMAT_BGR;

    const std::uint64_t stride = getStride(image.width, 24);
    if (stride > kMaxImageSize / image.height) {
        LOG((CLOG_WARN "png is too large: %ux%u", image.width, image.height));
        png_image_free(&image);
        return {};
    }

    std::string bmp;
    bmp.reserve(kHeaderSize + static_cast<size_t>(stride) * image.height);
    appendLE(bmp, kHeaderSize, 4);
    appendLE(bmp, image.width, 4);
    appendLE(bmp, image.height, 4);
    appendLE(bmp, 1, 2);        // planes
    appendLE(bmp, 24, 2);       // bits per pixel
    appendLE(bmp, 0, 4);        // compression
    appendLE(bmp, static_cast<std::uint32_t>(stride * image.height), 4);
    appendLE(bmp, 0, 4);        // horizontal resolution
    appendLE(bmp, 0, 4);        // vertical resolution
    appendLE(bmp, 0, 4);        // colors
    appendLE(bmp, 0, 4);        // important colors
    bmp.resize(kHeaderSize + static_cast<size_t>(stride) * image.height);

    // there's no transparency in this format, so put the image on white
    // background.  a negative stride means that the bottom row comes first.
    const png_color white = { 255, 255, 255 };
    if (!png_image_finish_read(&image, &white, &bmp[kHeaderSize],
                               -static_cast<png_int_32>(stride), NULL)) {
        LOG((CLOG_WARN "failed to read png: %s", image.message));
        png_image_free(&image);
        return {};
    }
    return bmp;
}
