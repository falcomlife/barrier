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

#include "barrier/ClipboardFiles.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <stdexcept>

namespace {

// file names can't contain this character on any platform
const char kSeparator = '\0';

void
writeInt(std::string& data, std::uint64_t value, int numBytes)
{
    for (int shift = 8 * (numBytes - 1); shift >= 0; shift -= 8) {
        data += static_cast<char>((value >> shift) & 0xff);
    }
}

class Reader {
public:
    Reader(const std::string& data) : m_data(data), m_offset(0) { }

    bool atEnd() const { return m_offset == m_data.size(); }

    std::uint64_t readInt(int numBytes)
    {
        need(numBytes);
        std::uint64_t value = 0;
        for (int i = 0; i < numBytes; ++i) {
            value = (value << 8) | static_cast<unsigned char>(m_data[m_offset++]);
        }
        return value;
    }

    std::string readString(size_t size)
    {
        need(size);
        std::string value = m_data.substr(m_offset, size);
        m_offset += size;
        return value;
    }

private:
    void need(size_t size) const
    {
        if (m_data.size() - m_offset < size) {
            throw std::runtime_error("truncated file list");
        }
    }

    const std::string& m_data;
    size_t m_offset;
};

// files that can be looked up by id
std::mutex s_remoteFilesMutex;
std::map<UInt32, std::weak_ptr<RemoteClipboardFiles>> s_remoteFiles;

} // namespace

//
// ClipboardFileList
//

std::string
ClipboardFileList::serialize() const
{
    std::string data = std::to_string(remoteID);
    data += kSeparator;
    data += revision;
    for (const std::string& path : paths) {
        data += kSeparator;
        data += path;
    }
    return data;
}

ClipboardFileList
ClipboardFileList::parse(const std::string& data)
{
    std::vector<std::string> fields;
    size_t begin = 0;
    while (begin <= data.size()) {
        size_t end = std::min<size_t>(data.find(kSeparator, begin), data.size());
        fields.push_back(data.substr(begin, end - begin));
        begin = end + 1;
    }

    ClipboardFileList list;
    if (fields.size() >= 2) {
        list.remoteID = static_cast<UInt32>(std::strtoul(fields[0].c_str(), nullptr, 10));
        list.revision = fields[1];
        list.paths.assign(fields.begin() + 2, fields.end());
    }
    return list;
}

//
// RemoteClipboardFiles
//

RemoteClipboardFiles::RemoteClipboardFiles(UInt32 id, const ClipboardFileEntries& entries,
                                           const Function& start, const Function& stop) :
    m_id(id),
    m_entries(entries),
    m_start(start),
    m_stop(stop),
    m_state(kIdle),
    m_nextObserver(0)
{
    // do nothing
}

RemoteClipboardFiles::~RemoteClipboardFiles()
{
    std::lock_guard<std::mutex> lock(s_remoteFilesMutex);
    s_remoteFiles.erase(m_id);
}

std::shared_ptr<RemoteClipboardFiles>
RemoteClipboardFiles::find(UInt32 id)
{
    std::lock_guard<std::mutex> lock(s_remoteFilesMutex);
    auto index = s_remoteFiles.find(id);
    return index == s_remoteFiles.end() ? nullptr : index->second.lock();
}

void
RemoteClipboardFiles::add(const std::shared_ptr<RemoteClipboardFiles>& files)
{
    std::lock_guard<std::mutex> lock(s_remoteFilesMutex);
    s_remoteFiles[files->m_id] = files;
}

void
RemoteClipboardFiles::start()
{
    // the state is changed immediately, although it's going to take a while
    // until anything happens, so that callers can rely on it
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == kIdle || m_state == kFailed) {
        m_progress.clear();
        m_state = m_start ? kReceiving : kFailed;
        if (m_start) {
            m_start();
        }
    }
}

void
RemoteClipboardFiles::stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == kReceiving) {
        m_progress.clear();
        m_state = kIdle;
        if (m_stop) {
            m_stop();
        }
    }
}

UInt32
RemoteClipboardFiles::addObserver(const Function& observer)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_observers[++m_nextObserver] = observer;
    return m_nextObserver;
}

void
RemoteClipboardFiles::removeObserver(UInt32 id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_observers.erase(id);
}

RemoteClipboardFiles::EState
RemoteClipboardFiles::getState() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

std::uint64_t
RemoteClipboardFiles::getReceived(size_t entry, barrier::fs::path& path) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto index = m_progress.find(entry);
    if (index == m_progress.end()) {
        return 0;
    }
    path = index->second.path;
    return index->second.size;
}

ClipboardFileList
RemoteClipboardFiles::getList() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_list;
}

void
RemoteClipboardFiles::setReceived(size_t entry, std::uint64_t size, const barrier::fs::path& path)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state != kReceiving) {
            return;
        }
        m_progress[entry] = Progress{ size, path };
    }
    notify();
}

void
RemoteClipboardFiles::setFinished(const ClipboardFileList& list)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_list = list;
    }
    changeState(kReceived);
}

void
RemoteClipboardFiles::setFailed()
{
    changeState(kFailed);
}

void
RemoteClipboardFiles::disconnect()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_start = nullptr;
        m_stop = nullptr;
        if (m_state == kReceived) {
            return;
        }
    }
    changeState(kFailed);
}

void
RemoteClipboardFiles::changeState(EState state)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = state;
    }
    notify();
}

void
RemoteClipboardFiles::notify()
{
    // observers might want to remove themselves
    std::vector<Function> observers;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& observer : m_observers) {
            observers.push_back(observer.second);
        }
    }
    for (const Function& observer : observers) {
        observer();
    }
}

//
// ClipboardFileEntry
//

std::string
serializeClipboardFileEntries(const ClipboardFileEntries& entries)
{
    // for each entry:
    // 1 byte  => flags
    // 8 bytes => file size
    // 8 bytes => time of last modification
    // 4 bytes => length n of path
    // n bytes => path
    std::string data;
    for (const ClipboardFileEntry& entry : entries) {
        writeInt(data, entry.flags, 1);
        writeInt(data, entry.size, 8);
        writeInt(data, static_cast<std::uint64_t>(entry.modified), 8);
        writeInt(data, entry.path.size(), 4);
        data += entry.path;
    }
    return data;
}

ClipboardFileEntries
parseClipboardFileEntries(const std::string& data)
{
    ClipboardFileEntries entries;
    Reader reader(data);
    while (!reader.atEnd()) {
        ClipboardFileEntry entry;
        entry.flags = static_cast<UInt8>(reader.readInt(1));
        entry.size = reader.readInt(8);
        entry.modified = static_cast<std::int64_t>(reader.readInt(8));
        entry.path = reader.readString(static_cast<size_t>(reader.readInt(4)));

        // the names are picked by the other computer.  make sure that it can't
        // make us write to any other place than the one intended.
        for (const std::string& name : splitClipboardFilePath(entry.path)) {
            if (name.empty() || name == "." || name == ".." ||
                name.find('\0') != std::string::npos) {
                throw std::runtime_error("invalid path in file list");
            }
        }
        if (entry.isDirectory()) {
            entry.size = 0;
        }
        entries.push_back(entry);
    }
    return entries;
}

std::vector<std::string>
splitClipboardFilePath(const std::string& path)
{
    std::vector<std::string> names;
    size_t begin = 0;
    for (;;) {
        size_t end = path.find('/', begin);
        if (end == std::string::npos) {
            names.push_back(path.substr(begin));
            return names;
        }
        names.push_back(path.substr(begin, end - begin));
        begin = end + 1;
    }
}

std::string
makeWindowsFileName(const std::string& name)
{
    std::string result = name;
    for (char& c : result) {
        if (static_cast<unsigned char>(c) < 32 ||
            std::string("<>:\"/\\|?*").find(c) != std::string::npos) {
            c = '_';
        }
    }

    // trailing dots and spaces are silently dropped by windows
    if (result.empty()) {
        return "_";
    }
    if (result.back() == '.' || result.back() == ' ') {
        result.back() = '_';
    }

    // device names are reserved even if they're followed by an extension
    std::string device = result.substr(0, result.find('.'));
    while (!device.empty() && device.back() == ' ') {
        device.pop_back();
    }
    for (char& c : device) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    static const char* const s_devices[] = { "CON", "PRN", "AUX", "NUL" };
    bool reserved = std::find(std::begin(s_devices), std::end(s_devices), device) !=
                                std::end(s_devices);
    if (device.size() == 4 && device[3] >= '1' && device[3] <= '9') {
        reserved = (device.compare(0, 3, "COM") == 0 || device.compare(0, 3, "LPT") == 0);
    }
    return reserved ? "_" + result : result;
}

std::string
makeNumberedFileName(const std::string& name, unsigned number)
{
    std::string suffix = " (" + std::to_string(number) + ")";
    size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) {
        return name + suffix;
    }
    return name.substr(0, dot) + suffix + name.substr(dot);
}
