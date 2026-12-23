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

#include "platform/MSWindowsClipboardFilesConverter.h"

#include "barrier/ClipboardFiles.h"
#include "common/win32/encoding_utilities.h"

#include <shellapi.h>
#include <ShlObj.h>

//
// MSWindowsClipboardFilesConverter
//

MSWindowsClipboardFilesConverter::MSWindowsClipboardFilesConverter()
{
    // do nothing
}

MSWindowsClipboardFilesConverter::~MSWindowsClipboardFilesConverter()
{
    // do nothing
}

IClipboard::EFormat
MSWindowsClipboardFilesConverter::getFormat() const
{
    return IClipboard::kFiles;
}

UINT
MSWindowsClipboardFilesConverter::getWin32Format() const
{
    return CF_HDROP;
}

HANDLE MSWindowsClipboardFilesConverter::fromIClipboard(const std::string& data) const
{
    // the paths are separated by null characters.  there's an additional one
    // at the end of the list.
    std::vector<WCHAR> paths;
    for (const std::string& path : ClipboardFileList::parse(data).paths) {
        std::vector<WCHAR> converted = utf8_to_win_char(path);
        paths.insert(paths.end(), converted.begin(), converted.end());
    }
    if (paths.empty()) {
        return NULL;
    }
    paths.push_back(0);

    const size_t size = paths.size() * sizeof(WCHAR);
    HGLOBAL gData = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE | GMEM_ZEROINIT,
                                sizeof(DROPFILES) + size);
    if (gData == NULL) {
        return NULL;
    }
    DROPFILES* dst = static_cast<DROPFILES*>(GlobalLock(gData));
    if (dst == NULL) {
        GlobalFree(gData);
        return NULL;
    }
    dst->pFiles = sizeof(DROPFILES);
    dst->fWide  = TRUE;
    memcpy(dst + 1, paths.data(), size);
    GlobalUnlock(gData);
    return gData;
}

std::string MSWindowsClipboardFilesConverter::toIClipboard(HANDLE data) const
{
    ClipboardFileList files;
    HDROP drop = static_cast<HDROP>(data);
    const UINT count = DragQueryFileW(drop, 0xffffffffu, NULL, 0);
    for (UINT i = 0; i < count; ++i) {
        std::vector<WCHAR> path(DragQueryFileW(drop, i, NULL, 0) + 1, 0);
        DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
        if (path[0] != 0) {
            files.paths.push_back(win_wchar_to_utf8(path.data()));
        }
    }

    // this changes even if the same files are copied again
    files.revision = std::to_string(GetClipboardSequenceNumber());
    return files.paths.empty() ? std::string() : files.serialize();
}
