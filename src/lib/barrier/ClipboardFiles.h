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

#include "common/basic_types.h"
#include "io/filesystem.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

//! Files on the clipboard of this computer
/*!
This is what the data of \c IClipboard::kFiles consists of.
*/
class ClipboardFileList {
public:
    ClipboardFileList() : remoteID(0) { }

    //! Identifies the copy operation
    /*!
    Copying the same files again yields a different revision, which is how
    we notice that their contents have to be transferred again.
    */
    std::string revision;

    //! Absolute paths (UTF-8) of the copied files and directories
    std::vector<std::string> paths;

    //! Files that aren't on this computer yet
    /*!
    If this isn't 0 then there are no paths, and the files can be retrieved
    with \c RemoteClipboardFiles::find().
    */
    UInt32 remoteID;

    std::string serialize() const;
    static ClipboardFileList parse(const std::string& data);
};

//! A file or directory that's transferred to another computer
class ClipboardFileEntry {
public:
    enum EFlags {
        kDirectory  = 0x01,
        kExecutable = 0x02
    };

    ClipboardFileEntry() : flags(0), size(0), modified(0) { }

    bool isDirectory() const { return (flags & kDirectory) != 0; }

    //! Returns true if this isn't in any of the transferred directories
    bool isTopLevel() const { return path.find('/') == std::string::npos; }

    UInt8 flags;

    //! Size in bytes, 0 for directories
    std::uint64_t size;

    //! Time of last modification in seconds since the epoch
    std::int64_t modified;

    //! Path (UTF-8) relative to the paste target, separated by slashes
    std::string path;
};

typedef std::vector<ClipboardFileEntry> ClipboardFileEntries;

//! Files that are still on another computer
/*!
Represents files on the clipboard that are transferred on demand.  Except for
the observers, which are called by the thread of the event queue, all methods
can be used by any thread.
*/
class RemoteClipboardFiles {
public:
    enum EState {
        kIdle,          //!< nobody has asked for the files yet
        kReceiving,
        kReceived,      //!< all files are available
        kFailed
    };

    typedef std::function<void()> Function;

    /*!
    \p start and \p stop are called when the transfer is supposed to begin or
    to be aborted.
    */
    RemoteClipboardFiles(UInt32 id, const ClipboardFileEntries& entries,
                         const Function& start, const Function& stop);
    ~RemoteClipboardFiles();

    RemoteClipboardFiles(const RemoteClipboardFiles&) = delete;
    RemoteClipboardFiles& operator=(const RemoteClipboardFiles&) = delete;

    //! Get files by id, returns NULL if they aren't available anymore
    static std::shared_ptr<RemoteClipboardFiles> find(UInt32 id);

    //! Make files available to find()
    static void add(const std::shared_ptr<RemoteClipboardFiles>& files);

    //! @name manipulators
    //@{

    //! Start the transfer unless it's been started already
    void start();

    //! Abort the transfer
    /*!
    It can be started again afterwards.
    */
    void stop();

    //! Call a function whenever anything changes, returns an id for removal
    UInt32 addObserver(const Function& observer);
    void removeObserver(UInt32 id);

    //@}
    //! @name accessors
    //@{

    const ClipboardFileEntries& getEntries() const { return m_entries; }

    EState getState() const;

    //! Get the number of bytes of a file that have been received so far
    /*!
    The data can be read from \p path.
    */
    std::uint64_t getReceived(size_t entry, barrier::fs::path& path) const;

    //! Get the local copies.  Must only be called in the kReceived state.
    ClipboardFileList getList() const;

    //@}
    //! @name methods for the class that transfers the files
    //@{

    void setReceived(size_t entry, std::uint64_t size, const barrier::fs::path& path);
    void setFinished(const ClipboardFileList& list);
    void setFailed();

    //! Call the observers
    void notify();

    //! There's no way to get at the files anymore
    void disconnect();

    //@}

private:
    void changeState(EState state);

private:
    struct Progress {
        std::uint64_t size;
        barrier::fs::path path;
    };

    const UInt32 m_id;
    const ClipboardFileEntries m_entries;

    mutable std::mutex m_mutex;
    Function m_start;
    Function m_stop;
    EState m_state;
    std::map<size_t, Progress> m_progress;
    ClipboardFileList m_list;
    UInt32 m_nextObserver;
    std::map<UInt32, Function> m_observers;
};

//! Convert entries to the format used on the network
std::string serializeClipboardFileEntries(const ClipboardFileEntries& entries);

//! Parse entries received from the network
/*!
Throws \c std::runtime_error if the data is malformed or if any path could
lead outside of the directory that the files are supposed to be stored in.
*/
ClipboardFileEntries parseClipboardFileEntries(const std::string& data);

//! Split a relative path into its components
std::vector<std::string> splitClipboardFilePath(const std::string& path);

//! Get a name that's valid on Windows
/*!
Replaces everything in the file name \p name that Windows doesn't allow
(such as colons, trailing dots or device names like "aux").
*/
std::string makeWindowsFileName(const std::string& name);

//! Get a variation of a file name
/*!
Returns e.g. "name (2).txt" for "name.txt".
*/
std::string makeNumberedFileName(const std::string& name, unsigned number);
