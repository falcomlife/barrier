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

#include "barrier/ClipboardFileTransfer.h"

#include "barrier/ProtocolUtil.h"
#include "barrier/protocol_types.h"
#include "io/IStream.h"
#include "mt/Thread.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "base/String.h"
#include "base/TMethodEventJob.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <list>
#include <mutex>
#include <set>
#include <stdexcept>

namespace fs = barrier::fs;

namespace {

// files are transferred in pieces of this size
const UInt32 kBlockSize = 32 * 1024;

// limits for the amount of data that's under way.  everything that's in there
// can delay mouse motion.
const double kMinWindow = kBlockSize;
const double kStartWindow = 4 * kBlockSize;
const double kMaxWindow = 16 * kBlockSize;

// matters if there are lots of tiny files
const size_t kMaxRequests = 64;

// slow down if answers take this much longer than the fastest one (in seconds)
const double kMaxExtraLatency = 0.03;

// the speed is averaged over this period (in seconds)
const double kBudgetPeriod = 0.05;

// the list of files is transferred as if it was a file with this index
const UInt32 kEntriesFile = 0xffffffffu;

// limits that keep us from choking on e.g. an entire drive
const size_t kMaxEntries = 100000;
const size_t kMaxEntriesSize = 64 * 1024 * 1024;

// don't fill up the disk completely
const std::uint64_t kMinFreeSpace = 64 * 1024 * 1024;

// how many sets of offered files remain available.  it can't be just the
// latest one because the previous files might still be in the middle of being
// pasted when something else is copied.
const size_t kMaxOffers = 4;

// how many sets of received files to keep on disk for the same reason
const size_t kMaxStoredTransfers = 4;

// it's worth telling the user about transfers that take longer (in seconds)
const double kNoticeableTime = 2.0;

enum EStatus {
    kStatusOkay,
    kStatusFailed
};

// identifies offers and fetches.  the numbers are never reused, not even by
// different connections.
UInt32
nextID()
{
    static std::atomic<UInt32> s_id(0);
    return ++s_id;
}

std::string
formatSize(std::uint64_t size)
{
    if (size < 1024 * 1024) {
        return barrier::string::sprintf("%.1f KB", size / 1024.0);
    }
    return barrier::string::sprintf("%.1f MB", size / (1024.0 * 1024.0));
}

UInt32
getBlockSize(std::uint64_t fileSize, UInt32 block)
{
    std::uint64_t offset = static_cast<std::uint64_t>(block) * kBlockSize;
    if (offset >= fileSize) {
        return 0;
    }
    return static_cast<UInt32>(std::min<std::uint64_t>(fileSize - offset, kBlockSize));
}

// IClipboard insists on being opened for any kind of access
class ClipboardAccess {
public:
    ClipboardAccess(const Clipboard& clipboard) : m_clipboard(clipboard) { m_clipboard.open(0); }
    ~ClipboardAccess() { m_clipboard.close(); }

private:
    const Clipboard& m_clipboard;
};

void
putFiles(Clipboard& clipboard, const ClipboardFileList& files)
{
    // file managers often provide the paths of the files as text too.  they're
    // of no use on another computer, but there are applications that would
    // rather paste the text than the files.
    ClipboardAccess access(clipboard);
    clipboard.remove(IClipboard::kText);
    clipboard.remove(IClipboard::kHTML);
    clipboard.add(IClipboard::kFiles, files.serialize());
}

class FunctionEventData : public EventData {
public:
    FunctionEventData(const std::function<void()>& function) : m_function(function) { }

    std::function<void()> m_function;
};

} // namespace

//
// ClipboardFileOptions
//

ClipboardFileOptions::ClipboardFileOptions() :
    maxSize(1024 * 1024 * 1024),
    maxSpeed(10 * 1024 * 1024),
    onPaste(true)
{
    // do nothing
}

bool
ClipboardFileOptions::set(OptionID id, OptionValue value)
{
    if (id == kOptionClipboardFileLimit) {
        maxSize = static_cast<std::uint64_t>(std::max<OptionValue>(value, 0)) * 1024 * 1024;
    }
    else if (id == kOptionClipboardFileSpeed) {
        maxSpeed = std::max<OptionValue>(value, 0) * 1024.0 * 1024.0;
    }
    else if (id == kOptionClipboardFilesOnPaste) {
        onPaste = (value != 0);
    }
    else {
        return false;
    }
    return true;
}

//
// ClipboardFileTransfer::Worker
//

// runs jobs one after another on a thread of its own
class ClipboardFileTransfer::Worker {
public:
    Worker() : m_quit(false) { }

    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_quit = true;
        }
        m_changed.notify_one();
        if (m_thread) {
            m_thread->wait();
        }
    }

    void run(const std::function<void()>& job)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_jobs.push_back(job);
        }
        m_changed.notify_one();

        // most of the time people don't copy files, so don't start the thread
        // until there's something to do
        if (!m_thread) {
            m_thread.reset(new Thread([this]() { loop(); }));
        }
    }

    // forget about all jobs that haven't been started yet
    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.clear();
    }

private:
    void loop()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_changed.wait(lock, [this]() { return m_quit || !m_jobs.empty(); });
                if (m_jobs.empty()) {
                    return;
                }
                job = m_jobs.front();
                m_jobs.pop_front();
            }
            job();
        }
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<std::function<void()>> m_jobs;
    bool m_quit;
    std::unique_ptr<Thread> m_thread;
};

//
// ClipboardFileTransfer::Source
//

// reads the files that we've offered
class ClipboardFileTransfer::Source {
public:
    Source() : m_quit(false), m_openOffer(0), m_openFile(kEntriesFile) { }

    // can be called by any thread
    void quit() { m_quit = true; }

    void add(UInt32 id, const std::vector<std::string>& paths)
    {
        Offer offer;
        offer.id = id;
        offer.paths = paths;
        offer.listed = false;
        m_offers.push_front(offer);
        if (m_offers.size() > kMaxOffers) {
            m_offers.pop_back();
        }
    }

    std::string read(UInt32 id, UInt32 file, UInt32 block)
    {
        auto index = std::find_if(m_offers.begin(), m_offers.end(),
                                [id](const Offer& offer) { return offer.id == id; });
        if (index == m_offers.end()) {
            throw std::runtime_error("the files aren't on the clipboard anymore");
        }

        // keep the ones that are being used for as long as possible
        m_offers.splice(m_offers.begin(), m_offers, index);
        Offer& offer = m_offers.front();
        if (!offer.listed) {
            list(offer);
        }

        std::uint64_t offset = static_cast<std::uint64_t>(block) * kBlockSize;
        if (file == kEntriesFile) {
            return offset < offer.data.size() ?
                offer.data.substr(static_cast<size_t>(offset), kBlockSize) : std::string();
        }

        if (file >= offer.entries.size() || getBlockSize(offer.entries[file].size, block) == 0) {
            throw std::runtime_error("request for data that doesn't exist");
        }
        if (m_openOffer != id || m_openFile != file) {
            close();
            barrier::open_utf8_path(m_stream, offer.files[file], std::ios::in | std::ios::binary);
            if (!m_stream.is_open()) {
                m_stream.clear();
                throw std::runtime_error("can't open \"" + offer.files[file].u8string() + "\"");
            }
            m_openOffer = id;
            m_openFile = file;
        }

        std::string data(getBlockSize(offer.entries[file].size, block), '\0');
        m_stream.seekg(static_cast<std::streamoff>(offset));
        m_stream.read(&data[0], data.size());
        if (static_cast<size_t>(m_stream.gcount()) != data.size()) {
            close();
            throw std::runtime_error("can't read \"" + offer.files[file].u8string() + "\"");
        }
        if (offset + data.size() == offer.entries[file].size) {
            // we're most likely done with this one
            close();
        }
        return data;
    }

private:
    struct Offer {
        UInt32 id;
        std::vector<std::string> paths;

        // everything below isn't known until we're asked for it
        bool listed;
        ClipboardFileEntries entries;
        std::vector<fs::path> files;
        std::string data;
    };

    void close()
    {
        m_stream.close();
        m_stream.clear();
        m_openOffer = 0;
        m_openFile = kEntriesFile;
    }

    // collect the copied files and everything in the copied directories
    void list(Offer& offer)
    {
        offer.entries.clear();
        offer.files.clear();

        std::set<std::string> names;
        for (const std::string& path : offer.paths) {
            fs::path file = fs::u8path(path);
            if (!file.has_filename()) {
                // trailing slash
                file = file.parent_path();
            }
            std::string name = file.filename().u8string();
            if (name.empty() || !file.has_relative_path()) {
                throw std::runtime_error("\"" + path + "\" can't be copied as a whole");
            }
            if (!fs::exists(file)) {
                throw std::runtime_error("\"" + path + "\" doesn't exist anymore");
            }

            // it's possible to copy files from different directories at once,
            // for instance from a list of search results
            std::string uniqueName = name;
            for (unsigned i = 2; !names.insert(uniqueName).second; ++i) {
                uniqueName = makeNumberedFileName(name, i);
            }
            add(offer, file, uniqueName);
        }

        offer.data = serializeClipboardFileEntries(offer.entries);
        offer.listed = true;
    }

    void add(Offer& offer, const fs::path& file, const std::string& path)
    {
        if (m_quit) {
            throw std::runtime_error("disconnected");
        }
        if (offer.entries.size() >= kMaxEntries) {
            throw std::runtime_error("too many files");
        }

        ClipboardFileEntry entry;
        entry.path = path;

        fs::file_status status = fs::status(file);
        if (!fs::is_directory(status) && !fs::is_regular_file(status)) {
            LOG((CLOG_WARN "clipboard: skipping \"%s\", it's neither a file nor a directory", file.u8string().c_str()));
            return;
        }

        entry.modified = std::chrono::duration_cast<std::chrono::seconds>(
                                fs::last_write_time(file).time_since_epoch()).count();
        if (fs::is_directory(status)) {
            entry.flags = ClipboardFileEntry::kDirectory;
        }
        else {
            entry.size = fs::file_size(file);
#if SYSAPI_UNIX
            if ((status.permissions() & fs::perms::owner_exec) != fs::perms::none) {
                entry.flags = ClipboardFileEntry::kExecutable;
            }
#endif
        }
        offer.entries.push_back(entry);
        offer.files.push_back(file);

        if (entry.isDirectory()) {
            for (const fs::directory_entry& child : fs::directory_iterator(file)) {
                if (fs::is_symlink(child.symlink_status()) && fs::is_directory(child.path())) {
                    // might very well be a loop
                    LOG((CLOG_WARN "clipboard: skipping \"%s\", it's a link to a directory", child.path().u8string().c_str()));
                    continue;
                }
                add(offer, child.path(), path + "/" + child.path().filename().u8string());
            }
        }
    }

private:
    std::atomic<bool> m_quit;

    // most recently used first
    std::list<Offer> m_offers;

    UInt32 m_openOffer;
    UInt32 m_openFile;
    std::ifstream m_stream;
};

//
// ClipboardFileTransfer::Destination
//

// stores the files that we've received
class ClipboardFileTransfer::Destination {
public:
    Destination(const fs::path& directory, const ClipboardFileEntries& entries) :
        m_parent(directory), m_entries(entries), m_openFile(kEntriesFile), m_written(0) { }

    // create the directories and all of the empty files
    void create()
    {
        fs::create_directories(m_parent);
        fs::permissions(m_parent, fs::perms::owner_all);
        removeOldTransfers();

        std::uint64_t size = 0;
        for (const ClipboardFileEntry& entry : m_entries) {
            size += entry.size;
        }
        std::error_code error;
        fs::space_info space = fs::space(m_parent, error);
        if (!error && space.available < size + kMinFreeSpace) {
            throw std::runtime_error("not enough free disk space");
        }

        m_directory = m_parent / barrier::string::sprintf("%010lld-%010u",
                                static_cast<long long>(std::time(nullptr)), nextID());
        fs::create_directory(m_directory);

        for (UInt32 i = 0; i < m_entries.size(); ++i) {
            fs::path file = m_directory;
            for (const std::string& name : splitClipboardFilePath(m_entries[i].path)) {
#if SYSAPI_WIN32
                file /= fs::u8path(makeWindowsFileName(name));
#else
                file /= fs::u8path(name);
#endif
            }
            m_files.push_back(file);
            if (m_entries[i].isDirectory()) {
                fs::create_directories(file);
            }
            else {
                fs::create_directories(file.parent_path());
                if (m_entries[i].size == 0) {
                    open(i);
                    close();
                }
            }
        }
    }

    // append data to a file.  the files have to be written one by one.
    // returns the path of the file.
    fs::path write(UInt32 file, const std::string& data)
    {
        if (m_openFile != file) {
            open(file);
        }
        // the data is supposed to be readable by others right away
        m_stream.write(data.data(), data.size());
        m_stream.flush();
        if (!m_stream) {
            throwWriteError(file);
        }
        m_written += data.size();
        if (m_written == m_entries[file].size) {
            close();
        }
        return m_files[file];
    }

    // returns the files and directories to put on the clipboard
    std::vector<std::string> finish()
    {
        std::vector<std::string> paths;
        for (size_t i = 0; i < m_entries.size(); ++i) {
            if (m_entries[i].isDirectory()) {
                setTime(i);
            }
            if (m_entries[i].isTopLevel()) {
                paths.push_back(m_files[i].make_preferred().u8string());
            }
        }
        return paths;
    }

    // remove an incomplete set of files
    void discard()
    {
        m_stream.close();
        if (!m_directory.empty()) {
            std::error_code error;
            fs::remove_all(m_directory, error);
        }
    }

private:
    void open(UInt32 file)
    {
        // names that differ in case only are fine on linux but not on windows.
        // the same goes for names we had to change.
        fs::path path = m_files[file];
        std::string name = path.filename().u8string();
        for (unsigned i = 2; fs::exists(path); ++i) {
            path.replace_filename(fs::u8path(makeNumberedFileName(name, i)));
        }
        m_files[file] = path;

        m_stream.clear();
        barrier::open_utf8_path(m_stream, path, std::ios::out | std::ios::binary);
        if (!m_stream.is_open()) {
            throwWriteError(file);
        }
        m_openFile = file;
        m_written = 0;
    }

    void close()
    {
        UInt32 file = m_openFile;
        m_openFile = kEntriesFile;
        m_stream.close();
        if (!m_stream) {
            throwWriteError(file);
        }

        setTime(file);
        if ((m_entries[file].flags & ClipboardFileEntry::kExecutable) != 0) {
            std::error_code error;
            fs::permissions(m_files[file], fs::perms::owner_exec, fs::perm_options::add, error);
        }
    }

    void setTime(size_t file)
    {
        // it's no big deal if this fails
        std::error_code error;
        fs::last_write_time(m_files[file],
                            fs::file_time_type(std::chrono::seconds(m_entries[file].modified)),
                            error);
    }

    void throwWriteError(UInt32 file)
    {
        throw std::runtime_error("can't write \"" + m_files[file].u8string() + "\"");
    }

    void removeOldTransfers()
    {
        std::vector<fs::path> directories;
        for (const fs::directory_entry& entry : fs::directory_iterator(m_parent)) {
            // don't touch anything that wasn't created by us
            std::string name = entry.path().filename().u8string();
            if (name.size() == 21 && name[10] == '-' &&
                name.find_first_not_of("0123456789-") == std::string::npos) {
                directories.push_back(entry.path());
            }
        }

        // the names start with the time of creation
        std::sort(directories.begin(), directories.end());
        for (size_t i = 0; i + kMaxStoredTransfers <= directories.size(); ++i) {
            std::error_code error;
            fs::remove_all(directories[i], error);
        }
    }

private:
    const fs::path m_parent;
    const ClipboardFileEntries m_entries;
    fs::path m_directory;
    std::vector<fs::path> m_files;

    UInt32 m_openFile;
    std::ofstream m_stream;
    std::uint64_t m_written;
};

//
// ClipboardFileTransfer::Fetch
//

struct ClipboardFileTransfer::Fetch {
    enum EState {
        kListing,       // waiting for the list of files
        kWaiting,       // waiting for someone to paste the files
        kCreating,      // creating directories
        kReceiving
    };

    UInt32 id;
    UInt32 offer;
    EState state;
    Clipboard clipboard;
    Callback callback;

    std::string data;
    ClipboardFileEntries entries;
    std::uint64_t size;

    // only used when files are transferred on demand
    std::shared_ptr<RemoteClipboardFiles> remote;

    std::shared_ptr<Destination> destination;
    Stopwatch stopwatch;

    // what to request next
    UInt32 file;
    UInt32 block;

    // number of bytes that are still missing
    std::uint64_t missing;

    // progress of the file that's being written
    UInt32 writtenFile;
    std::uint64_t written;
};

//
// ClipboardFileTransfer
//

ClipboardFileTransfer::ClipboardFileTransfer(IEventQueue* events, barrier::IStream* stream,
                                             const ClipboardFileOptions& options,
                                             const fs::path& directory) :
    m_events(events),
    m_stream(stream),
    m_options(options),
    m_directory(directory),
    m_jobDoneEvent(events->forClipboard().clipboardFileJobDone()),
    m_current(0),
    m_bytesUnderWay(0),
    m_window(kStartWindow),
    m_minLatency(0.0),
    m_lastSlowdown(0.0),
    m_budget(0.0),
    m_budgetTime(0.0),
    m_timer(NULL),
    m_source(std::make_shared<Source>()),
    m_worker(new Worker)
{
    m_events->adoptHandler(m_jobDoneEvent, this,
                            new TMethodEventJob<ClipboardFileTransfer>(this,
                                &ClipboardFileTransfer::handleJobDone));
}

ClipboardFileTransfer::~ClipboardFileTransfer()
{
    // there's no point in finishing what's been queued
    m_source->quit();
    m_worker->clear();
    while (!m_fetches.empty()) {
        dropFetch(m_fetches.begin()->first);
    }
    m_worker.reset();

    stopTimer();
    m_events->removeHandler(m_jobDoneEvent, this);
}

void
ClipboardFileTransfer::offerFiles(ClipboardID id, Clipboard& clipboard)
{
    ClipboardAccess access(clipboard);
    ClipboardFileList files = ClipboardFileList::parse(clipboard.get(IClipboard::kFiles));
    clipboard.remove(IClipboard::kFiles);

    // the selection never contains files on X11, and on other systems it's
    // the same as the clipboard.
    if (id != kClipboardClipboard || m_options.maxSize == 0) {
        return;
    }
    if (files.remoteID != 0) {
        LOG((CLOG_INFO "clipboard: files can't be transferred between two clients unless that's done automatically (see option clipboardFilesOnPaste)"));
        return;
    }
    if (files.paths.empty()) {
        return;
    }

    LOG((CLOG_INFO "clipboard: offering %d item(s) to the other screen", (int)files.paths.size()));
    UInt32 offer = nextID();
    std::vector<std::string> paths = files.paths;
    m_worker->run([this, offer, paths]() { m_source->add(offer, paths); });

    std::string data;
    for (int shift = 24; shift >= 0; shift -= 8) {
        data += static_cast<char>((offer >> shift) & 0xff);
    }
    clipboard.add(IClipboard::kFiles, data);
}

void
ClipboardFileTransfer::fetchFiles(ClipboardID id, Clipboard& clipboard, const Callback& callback)
{
    std::string data;
    {
        ClipboardAccess access(clipboard);
        data = clipboard.get(IClipboard::kFiles);
        clipboard.remove(IClipboard::kFiles);
    }
    if (id != kClipboardClipboard) {
        return;
    }

    cancelFetch(id);
    if (data.size() != 4 || m_options.maxSize == 0) {
        return;
    }
#if WINAPI_CARBON
    // there's no way to put files on the clipboard yet
    return;
#endif

    std::unique_ptr<Fetch> fetch(new Fetch());
    fetch->id = nextID();
    fetch->offer = 0;
    for (char c : data) {
        fetch->offer = (fetch->offer << 8) | static_cast<unsigned char>(c);
    }
    fetch->state = Fetch::kListing;
    fetch->clipboard = clipboard;
    fetch->callback = callback;
    fetch->size = 0;

    m_current = fetch->id;
    Fetch& added = *fetch;
    m_fetches[added.id] = std::move(fetch);
    request(added, kEntriesFile, 0, 0);
}

void
ClipboardFileTransfer::cancelFetch(ClipboardID id)
{
    if (id != kClipboardClipboard) {
        return;
    }

    Fetch* fetch = findFetch(m_current);
    m_current = 0;
    if (fetch != NULL) {
        bool pasting = fetch->remote &&
            (fetch->state == Fetch::kCreating || fetch->state == Fetch::kReceiving);
        if (!pasting) {
            LOG((CLOG_DEBUG "clipboard: not interested in files anymore"));
            dropFetch(fetch->id);
        }
    }
}

bool
ClipboardFileTransfer::handleRequest()
{
    UInt32 offer, file, block;
    if (!ProtocolUtil::readf(m_stream, kMsgQClipboardFile + 4, &offer, &file, &block)) {
        return false;
    }

    m_worker->run([this, offer, file, block]() {
        UInt8 status = kStatusOkay;
        std::string data;
        try {
            data = m_source->read(offer, file, block);
        }
        catch (const std::exception& e) {
            LOG((CLOG_WARN "clipboard: can't send files: %s", e.what()));
            status = kStatusFailed;
            data = std::string(e.what()).substr(0, kBlockSize);
        }
        post([this, offer, file, block, status, data]() {
            ProtocolUtil::writef(m_stream, kMsgDClipboardFile, offer, file, block, status, &data);
        });
    });
    return true;
}

bool
ClipboardFileTransfer::handleData()
{
    UInt32 offer, file, block;
    UInt8 status;
    std::string data;
    if (!ProtocolUtil::readf(m_stream, kMsgDClipboardFile + 4,
                             &offer, &file, &block, &status, &data)) {
        return false;
    }

    if (m_requests.empty() || m_requests.front().offer != offer ||
        m_requests.front().file != file || m_requests.front().block != block) {
        // we've never asked for this
        return false;
    }
    Request request = m_requests.front();
    m_requests.pop_front();
    adjustWindow(request);

    // the fetch might have been cancelled or restarted in the meantime
    Fetch* fetch = findFetch(request.fetch);
    if (fetch == NULL || fetch->destination != request.destination) {
        m_bytesUnderWay -= request.size;
        requestMore();
        return true;
    }

    if (status != kStatusOkay || (request.size != 0 && request.size != data.size())) {
        m_bytesUnderWay -= request.size;
        failFetch(request.fetch, status != kStatusOkay ? data : "unexpected data");
        requestMore();
        return true;
    }

    if (file == kEntriesFile) {
        receiveEntries(*fetch, data);
        return true;
    }

    m_worker->run([this, request, data]() {
        std::string error;
        fs::path path;
        try {
            path = request.destination->write(request.file, data);
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        post([this, request, path, error]() {
            m_bytesUnderWay -= request.size;
            Fetch* fetch = findFetch(request.fetch);
            if (fetch != NULL && fetch->destination == request.destination) {
                if (!error.empty()) {
                    failFetch(request.fetch, error);
                }
                else {
                    if (fetch->writtenFile != request.file) {
                        fetch->writtenFile = request.file;
                        fetch->written = 0;
                    }
                    fetch->written += request.size;
                    fetch->missing -= request.size;
                    if (fetch->remote) {
                        fetch->remote->setReceived(request.file, fetch->written, path);
                    }
                    if (fetch->missing == 0) {
                        finishFetch(request.fetch);
                    }
                }
            }
            requestMore();
        });
    });
    return true;
}

void
ClipboardFileTransfer::post(const std::function<void()>& function)
{
    Event event(m_jobDoneEvent, this);
    event.setDataObject(new FunctionEventData(function));
    m_events->addEvent(event);
}

void
ClipboardFileTransfer::handleJobDone(const Event& event, void*)
{
    static_cast<FunctionEventData*>(event.getDataObject())->m_function();
}

ClipboardFileTransfer::Fetch*
ClipboardFileTransfer::findFetch(UInt32 id)
{
    auto index = m_fetches.find(id);
    return index == m_fetches.end() ? NULL : index->second.get();
}

void
ClipboardFileTransfer::receiveEntries(Fetch& fetch, const std::string& data)
{
    fetch.data += data;
    if (fetch.data.size() > kMaxEntriesSize) {
        failFetch(fetch.id, "too many files");
        return;
    }
    if (data.size() == kBlockSize) {
        request(fetch, kEntriesFile, static_cast<UInt32>(fetch.data.size() / kBlockSize), 0);
        return;
    }

    try {
        fetch.entries = parseClipboardFileEntries(fetch.data);
    }
    catch (const std::exception& e) {
        failFetch(fetch.id, e.what());
        return;
    }
    fetch.data.clear();

    if (fetch.entries.empty() || fetch.entries.size() > kMaxEntries) {
        failFetch(fetch.id, fetch.entries.empty() ? "nothing to copy" : "too many files");
        return;
    }
    for (const ClipboardFileEntry& entry : fetch.entries) {
        // compare it like this because the sum might overflow
        if (fetch.size > m_options.maxSize || entry.size > m_options.maxSize - fetch.size) {
            failFetch(fetch.id, "they are larger than " + formatSize(m_options.maxSize) +
                                ", which is the limit set by the server");
            return;
        }
        fetch.size += entry.size;
    }

    fetch.state = Fetch::kWaiting;
    if (!m_options.onPaste) {
        startFetch(fetch.id);
        return;
    }

    UInt32 id = fetch.id;
    fetch.remote = std::make_shared<RemoteClipboardFiles>(id, fetch.entries,
        [this, id]() { post([this, id]() { startFetch(id); }); },
        [this, id]() { post([this, id]() { stopFetch(id); }); });
    RemoteClipboardFiles::add(fetch.remote);
    LOG((CLOG_INFO "clipboard: %d file(s), %s, will be transferred when they are pasted", (int)fetch.entries.size(), formatSize(fetch.size).c_str()));

    ClipboardFileList files;
    files.remoteID = id;
    putFiles(fetch.clipboard, files);
    fetch.callback(fetch.clipboard);
}

void
ClipboardFileTransfer::startFetch(UInt32 id)
{
    Fetch* fetch = findFetch(id);
    if (fetch == NULL || fetch->state != Fetch::kWaiting) {
        return;
    }

    std::string info = barrier::string::sprintf("clipboard: receiving %d file(s), %s",
                                (int)fetch->entries.size(), formatSize(fetch->size).c_str());
    if (m_options.maxSpeed > 0.0 && fetch->size / m_options.maxSpeed > kNoticeableTime) {
        LOG((CLOG_NOTE "%s", info.c_str()));
    }
    else {
        LOG((CLOG_INFO "%s", info.c_str()));
    }

    fetch->state = Fetch::kCreating;
    fetch->file = 0;
    fetch->block = 0;
    fetch->missing = fetch->size;
    fetch->writtenFile = kEntriesFile;
    fetch->written = 0;
    fetch->stopwatch.reset();
    fetch->destination = std::make_shared<Destination>(m_directory, fetch->entries);

    std::shared_ptr<Destination> destination = fetch->destination;
    m_worker->run([this, id, destination]() {
        std::string error;
        try {
            destination->create();
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        post([this, id, destination, error]() {
            Fetch* fetch = findFetch(id);
            if (fetch == NULL || fetch->destination != destination) {
                return;
            }
            if (!error.empty()) {
                failFetch(id, error);
                return;
            }
            fetch->state = Fetch::kReceiving;
            if (fetch->missing == 0) {
                finishFetch(id);
            }
            requestMore();
        });
    });
}

void
ClipboardFileTransfer::stopFetch(UInt32 id)
{
    Fetch* fetch = findFetch(id);
    if (fetch == NULL || !fetch->destination) {
        return;
    }

    LOG((CLOG_INFO "clipboard: transfer of files stopped"));
    std::shared_ptr<Destination> destination = fetch->destination;
    m_worker->run([destination]() { destination->discard(); });
    fetch->destination.reset();
    fetch->state = Fetch::kWaiting;
    if (fetch->remote) {
        // someone might be waiting for data that won't arrive
        fetch->remote->notify();
    }

    // it can only be started again if it's still on the clipboard
    if (id != m_current) {
        dropFetch(id);
    }
}

void
ClipboardFileTransfer::failFetch(UInt32 id, const std::string& reason)
{
    LOG((CLOG_WARN "clipboard: can't receive files: %s", reason.c_str()));

    Fetch* fetch = findFetch(id);
    if (fetch == NULL) {
        return;
    }
    if (!fetch->remote) {
        dropFetch(id);
        return;
    }

    // it might work the next time someone tries to paste the files
    std::shared_ptr<RemoteClipboardFiles> remote = fetch->remote;
    stopFetch(id);
    remote->setFailed();
}

void
ClipboardFileTransfer::dropFetch(UInt32 id)
{
    auto index = m_fetches.find(id);
    if (index == m_fetches.end()) {
        return;
    }
    std::unique_ptr<Fetch> fetch = std::move(index->second);
    m_fetches.erase(index);
    if (m_current == id) {
        m_current = 0;
    }

    if (fetch->destination) {
        std::shared_ptr<Destination> destination = fetch->destination;
        m_worker->run([destination]() { destination->discard(); });
    }
    if (fetch->remote) {
        fetch->remote->disconnect();
    }
}

void
ClipboardFileTransfer::finishFetch(UInt32 id)
{
    std::shared_ptr<Destination> destination = findFetch(id)->destination;
    m_worker->run([this, id, destination]() {
        ClipboardFileList files;
        files.revision = std::to_string(id);
        files.paths = destination->finish();
        post([this, id, destination, files]() {
            Fetch* found = findFetch(id);
            if (found == NULL || found->destination != destination) {
                return;
            }
            std::unique_ptr<Fetch> fetch = std::move(m_fetches[id]);
            m_fetches.erase(id);

            double time = fetch->stopwatch.getTime();
            std::string info = barrier::string::sprintf("clipboard: received %d file(s), %s in %.1f s",
                                (int)fetch->entries.size(), formatSize(fetch->size).c_str(), time);
            if (time > kNoticeableTime) {
                LOG((CLOG_NOTE "%s", info.c_str()));
            }
            else {
                LOG((CLOG_INFO "%s", info.c_str()));
            }

            if (fetch->remote) {
                fetch->remote->setFinished(files);
            }

            // from now on there's no need for another transfer
            if (m_current == id) {
                m_current = 0;
                putFiles(fetch->clipboard, files);
                fetch->callback(fetch->clipboard);
            }
        });
    });
}

void
ClipboardFileTransfer::request(Fetch& fetch, UInt32 file, UInt32 block, UInt32 size)
{
    Request request = { fetch.id, fetch.destination, fetch.offer, file, block, size,
                        m_clock.getTime() };
    m_requests.push_back(request);
    m_bytesUnderWay += size;
    ProtocolUtil::writef(m_stream, kMsgQClipboardFile, fetch.offer, file, block);
}

void
ClipboardFileTransfer::requestMore()
{
    // refill the budget.  it's limited because otherwise there'd be a burst of
    // data after each pause.
    double now = m_clock.getTime();
    if (m_options.maxSpeed > 0.0) {
        m_budget += (now - m_budgetTime) * m_options.maxSpeed;
        m_budget = std::min<double>(m_budget, m_options.maxSpeed * kBudgetPeriod);
    }
    else {
        m_budget = kMaxWindow;
    }
    m_budgetTime = now;

    for (auto& index : m_fetches) {
        Fetch& fetch = *index.second;
        if (fetch.state != Fetch::kReceiving) {
            continue;
        }

        while (fetch.file < fetch.entries.size()) {
            UInt32 size = getBlockSize(fetch.entries[fetch.file].size, fetch.block);
            if (size == 0) {
                // directory, empty file or end of file
                ++fetch.file;
                fetch.block = 0;
                continue;
            }

            if (m_requests.size() >= kMaxRequests ||
                (m_bytesUnderWay != 0 && m_bytesUnderWay + size > m_window)) {
                // we'll be back when something has arrived
                return;
            }
            if (m_options.maxSpeed > 0.0 && m_budget <= 0.0) {
                if (m_timer == NULL) {
                    double delay = std::max<double>(-m_budget / m_options.maxSpeed, 0.001);
                    m_timer = m_events->newOneShotTimer(delay, NULL);
                    m_events->adoptHandler(Event::kTimer, m_timer,
                            new TMethodEventJob<ClipboardFileTransfer>(this,
                                &ClipboardFileTransfer::handleTimer));
                }
                return;
            }

            if (m_requests.empty()) {
                // things might have changed since the last time
                m_minLatency = 0.0;
            }
            m_budget -= size;
            request(fetch, fetch.file, fetch.block, size);
            ++fetch.block;
        }
    }
}

void
ClipboardFileTransfer::handleTimer(const Event&, void*)
{
    stopTimer();
    requestMore();
}

void
ClipboardFileTransfer::stopTimer()
{
    if (m_timer != NULL) {
        m_events->removeHandler(Event::kTimer, m_timer);
        m_events->deleteTimer(m_timer);
        m_timer = NULL;
    }
}

void
ClipboardFileTransfer::adjustWindow(const Request& request)
{
    if (request.size == 0) {
        // it can take very long to list all files
        return;
    }

    double now = m_clock.getTime();
    double latency = now - request.time;
    if (m_minLatency == 0.0 || latency < m_minLatency) {
        m_minLatency = latency;
    }

    if (latency > m_minLatency + kMaxExtraLatency) {
        // the data is piling up somewhere.  the effect of slowing down can't
        // be seen until the requests we've already sent have been answered.
        if (request.time >= m_lastSlowdown) {
            m_window = std::max<double>(m_window / 2, kMinWindow);
            m_lastSlowdown = now;
            LOG((CLOG_DEBUG1 "clipboard: latency is %.0f ms, slowing down", 1000.0 * latency));
        }
    }
    else {
        m_window = std::min<double>(m_window + kBlockSize * request.size / m_window, kMaxWindow);
    }
}
