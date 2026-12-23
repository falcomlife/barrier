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

#include "barrier/Clipboard.h"
#include "barrier/ClipboardFiles.h"
#include "barrier/clipboard_types.h"
#include "barrier/option_types.h"
#include "base/Event.h"
#include "base/Stopwatch.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>

class EventQueueTimer;
class IEventQueue;
namespace barrier { class IStream; }

//! Settings for the transfer of files on the clipboard
class ClipboardFileOptions {
public:
    ClipboardFileOptions();

    //! Set option, returns false if \p id is something else
    bool set(OptionID id, OptionValue value);

    //! Maximum total size of copied files in bytes, 0 disables the transfer
    std::uint64_t maxSize;

    //! Maximum speed in bytes per second, 0 if unlimited
    double maxSpeed;

    //! When to transfer files
    /*!
    If true then files are transferred when they're pasted, otherwise as soon
    as the cursor moves to another screen.
    */
    bool onPaste;
};

//! Transfers copied files between two computers
/*!
There's one instance on either side of a connection.

A clipboard that contains files is sent with a small offer in place of the
file list.  The receiving side then asks for the files piece by piece, either
immediately or when they're pasted, and stores them in a local directory.

Mouse and keyboard events use the same connection and have to queue up behind
the file data.  To keep them responsive the receiving side never asks for more
than a few pieces at once, doesn't exceed the configured speed, and slows down
even further if the answers start to take longer than usual, since that means
that the network can't keep up.

All methods must be called by the thread that runs the event queue.  Files
are only accessed by a separate thread since that can block.
*/
class ClipboardFileTransfer {
public:
    //! Called when the clipboard is supposed to be updated
    typedef std::function<void(const Clipboard&)> Callback;

    /*!
    Received files are stored in subdirectories of \p directory.  \p options
    can be changed at any time.
    */
    ClipboardFileTransfer(IEventQueue* events, barrier::IStream* stream,
                          const ClipboardFileOptions& options,
                          const barrier::fs::path& directory);
    ~ClipboardFileTransfer();

    ClipboardFileTransfer(const ClipboardFileTransfer&) = delete;
    ClipboardFileTransfer& operator=(const ClipboardFileTransfer&) = delete;

    //! @name manipulators
    //@{

    //! Prepare a clipboard for being sent
    /*!
    Replaces the files on \p clipboard by an offer to transfer them.
    */
    void                offerFiles(ClipboardID id, Clipboard& clipboard);

    //! Process a clipboard that has been received
    /*!
    Removes the offer from \p clipboard, if there's any.  \p callback is
    called with a clipboard that contains the files when they are ready to be
    pasted, which might be never.
    */
    void                fetchFiles(ClipboardID id, Clipboard& clipboard,
                            const Callback& callback);

    //! Notify that the contents of a clipboard have been superseded
    /*!
    Files that are being pasted at the moment are still transferred, but the
    clipboard won't be updated anymore.
    */
    void                cancelFetch(ClipboardID id);

    //! Handle \c kMsgQClipboardFile
    /*!
    Returns false if the message is malformed.
    */
    bool                handleRequest();

    //! Handle \c kMsgDClipboardFile
    /*!
    Returns false if the message is malformed.
    */
    bool                handleData();

    //@}

private:
    class Worker;
    class Source;
    class Destination;
    struct Fetch;

    struct Request {
        UInt32 fetch;
        // where the data is going to be stored, NULL for the list of files
        std::shared_ptr<Destination> destination;
        UInt32 offer;
        UInt32 file;
        UInt32 block;
        // number of bytes we expect to get, 0 for the list of files because
        // that isn't known
        UInt32 size;
        double time;
    };

    // run a function on the thread of the event queue
    void                post(const std::function<void()>& function);
    void                handleJobDone(const Event&, void*);

    Fetch*              findFetch(UInt32 id);
    void                receiveEntries(Fetch&, const std::string& data);
    void                startFetch(UInt32 id);
    void                stopFetch(UInt32 id);
    void                failFetch(UInt32 id, const std::string& reason);
    void                dropFetch(UInt32 id);
    void                finishFetch(UInt32 id);

    void                request(Fetch&, UInt32 file, UInt32 block, UInt32 size);
    void                requestMore();
    void                handleTimer(const Event&, void*);
    void                stopTimer();
    void                adjustWindow(const Request&);

private:
    IEventQueue*        m_events;
    barrier::IStream*   m_stream;
    const ClipboardFileOptions& m_options;
    const barrier::fs::path m_directory;
    Event::Type         m_jobDoneEvent;

    // all files we're receiving or could receive, oldest first
    std::map<UInt32, std::unique_ptr<Fetch>> m_fetches;

    // the fetch that the clipboard is about, 0 if none
    UInt32              m_current;

    // requests that haven't been answered yet.  the answers arrive in the
    // same order.
    std::deque<Request> m_requests;

    // number of bytes that have been requested but not written to disk yet
    UInt32              m_bytesUnderWay;

    // limit for m_bytesUnderWay, changes according to the network's latency
    double              m_window;
    double              m_minLatency;
    double              m_lastSlowdown;

    // number of bytes we may request without exceeding the maximum speed
    double              m_budget;
    double              m_budgetTime;
    EventQueueTimer*    m_timer;
    Stopwatch           m_clock;

    // only used by the worker thread
    std::shared_ptr<Source>     m_source;

    // the thread has to be stopped before anything else is destroyed
    std::unique_ptr<Worker>     m_worker;
};
