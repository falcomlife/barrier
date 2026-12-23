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

#include "platform/XWindowsClipboardFilesConverter.h"

#include "barrier/ClipboardFiles.h"

#include <cstring>

namespace {

std::string
pathToUri(const std::string& path)
{
    static const char* const s_hex = "0123456789ABCDEF";
    static const char* const s_unreserved =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/";

    std::string uri = "file://";
    for (char c : path) {
        if (std::strchr(s_unreserved, c) != NULL) {
            uri += c;
        }
        else {
            uri += '%';
            uri += s_hex[static_cast<unsigned char>(c) >> 4];
            uri += s_hex[static_cast<unsigned char>(c) & 15];
        }
    }
    return uri;
}

int
hexDigit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// returns an empty string if it's not a local file
std::string
uriToPath(const std::string& uri)
{
    size_t begin;
    if (uri.compare(0, 7, "file://") == 0) {
        begin = uri.find('/', 7);
        if (begin == std::string::npos) {
            return {};
        }
        std::string host = uri.substr(7, begin - 7);
        if (!host.empty() && host != "localhost") {
            return {};
        }
    }
    else if (uri.compare(0, 6, "file:/") == 0) {
        begin = 5;
    }
    else {
        return {};
    }

    std::string path;
    for (size_t i = begin; i < uri.size(); ++i) {
        if (uri[i] != '%') {
            path += uri[i];
            continue;
        }
        int high = (i + 1 < uri.size()) ? hexDigit(uri[i + 1]) : -1;
        int low  = (i + 2 < uri.size()) ? hexDigit(uri[i + 2]) : -1;
        if (high < 0 || low < 0 || (high == 0 && low == 0)) {
            return {};
        }
        path += static_cast<char>(high * 16 + low);
        i += 2;
    }
    return path;
}

} // namespace

//
// XWindowsClipboardFilesConverter
//

XWindowsClipboardFilesConverter::XWindowsClipboardFilesConverter(
                Display* display, EType type) :
    m_type(type),
    m_atom(XInternAtom(display, type == kUriList ?
                                "text/uri-list" : "x-special/gnome-copied-files", False))
{
    // do nothing
}

XWindowsClipboardFilesConverter::~XWindowsClipboardFilesConverter()
{
    // do nothing
}

IClipboard::EFormat
XWindowsClipboardFilesConverter::getFormat() const
{
    return IClipboard::kFiles;
}

Atom
XWindowsClipboardFilesConverter::getAtom() const
{
    return m_atom;
}

int
XWindowsClipboardFilesConverter::getDataSize() const
{
    return 8;
}

std::string XWindowsClipboardFilesConverter::fromIClipboard(const std::string& data) const
{
    // the first line of the gnome format is the action.  there must not be a
    // line break at the end.
    std::string result = (m_type == kGnomeCopiedFiles) ? "copy" : "";
    for (const std::string& path : ClipboardFileList::parse(data).paths) {
        if (m_type == kGnomeCopiedFiles) {
            result += "\n" + pathToUri(path);
        }
        else {
            result += pathToUri(path) + "\r\n";
        }
    }
    return result;
}

std::string XWindowsClipboardFilesConverter::toIClipboard(const std::string& data) const
{
    // the action is skipped just like comments in an uri list because it isn't
    // a uri.  files that have been cut are copied nevertheless.
    ClipboardFileList files;
    size_t begin = 0;
    while (begin < data.size()) {
        size_t end = data.find_first_of(std::string("\r\n\0", 3), begin);
        if (end == std::string::npos) {
            end = data.size();
        }
        std::string path = uriToPath(data.substr(begin, end - begin));
        if (!path.empty()) {
            files.paths.push_back(path);
        }
        begin = end + 1;
    }
    return files.paths.empty() ? std::string() : files.serialize();
}
