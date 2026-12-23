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

#pragma once

#include "barrier/ClipboardFiles.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <objidl.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

class Thread;

//! Puts files on the clipboard that aren't on this computer yet
/*!
The transfer starts when an application pastes the files, which it reads while
they are arriving.  This works with Windows Explorer (which shows its usual
progress dialog) and other applications that support virtual files.

It uses a separate thread because reading the data blocks that thread, whereas
the main thread is needed to receive it.
*/
class MSWindowsRemoteFiles {
public:
    //! Clipboard format and its data
    typedef std::vector<std::pair<UINT, std::string>> Formats;

    MSWindowsRemoteFiles();
    ~MSWindowsRemoteFiles();

    MSWindowsRemoteFiles(const MSWindowsRemoteFiles&) = delete;
    MSWindowsRemoteFiles& operator=(const MSWindowsRemoteFiles&) = delete;

    //! Allow the applications of the user to access our COM objects
    /*!
    When barrier is started by its service it may run with higher privileges
    than Windows Explorer, which wouldn't be able to read the files then.
    This must be called right after COM has been initialized.
    */
    static void            allowAccess();

    //! Replace the contents of the clipboard
    /*!
    Puts \p files and the data in \p otherFormats on the clipboard.  Returns
    false if that's not possible.
    */
    bool                setClipboard(const std::shared_ptr<RemoteClipboardFiles>& files,
                            const Formats& otherFormats);

    //! Test if there are files on the clipboard that don't exist on disk
    static bool            hasVirtualFiles();

    //! Create the object that provides the files to other applications
    static IDataObject*    createDataObject(const std::shared_ptr<RemoteClipboardFiles>& files,
                            const Formats& otherFormats);

private:
    void                threadFunc();

private:
    struct Job;

    static LRESULT CALLBACK    wndProc(HWND, UINT, WPARAM, LPARAM);

    std::unique_ptr<Thread>    m_thread;
    DWORD                m_threadID;
    HANDLE                m_ready;

    // receives requests to change the clipboard
    HWND                m_window;

    // what we've put on the clipboard most recently.  only used by the thread.
    IDataObject*        m_current;
};
