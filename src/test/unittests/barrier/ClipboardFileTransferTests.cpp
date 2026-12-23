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

#define BARRIER_TEST_ENV

#include "barrier/ClipboardFileTransfer.h"

#include "barrier/protocol_types.h"
#include "io/IStream.h"
#include "base/Stopwatch.h"
#include "base/TMethodEventJob.h"

#include "test/global/gtest.h"
#include "test/global/TestEventQueue.h"

#include <chrono>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <sstream>

namespace fs = barrier::fs;

namespace {

//! Passes messages to another instance of itself, possibly via a slow network
class FakeStream : public barrier::IStream {
public:
    FakeStream() : m_peer(NULL), m_bandwidth(0.0), m_busyUntil(0.0), m_offset(0) { }

    void deliver()
    {
        while (!m_queue.empty() && m_queue.front().first <= m_clock.getTime()) {
            m_input = m_queue.front().second;
            m_queue.pop_front();
            m_offset = 0;
            m_receive(m_input.substr(0, 4));
        }
    }

    virtual void write(const void* buffer, UInt32 n)
    {
        double now = m_clock.getTime();
        m_busyUntil = std::max<double>(now, m_busyUntil);
        if (m_bandwidth > 0.0) {
            m_busyUntil += n / m_bandwidth;
        }
        m_peer->m_queue.push_back(std::make_pair(m_busyUntil,
                                std::string(static_cast<const char*>(buffer), n)));
    }

    virtual UInt32 read(void* buffer, UInt32 n)
    {
        n = std::min<UInt32>(n, static_cast<UInt32>(m_input.size() - m_offset));
        std::memcpy(buffer, m_input.data() + m_offset, n);
        m_offset += n;
        return n;
    }

    virtual void close() { }
    virtual void flush() { }
    virtual void shutdownInput() { }
    virtual void shutdownOutput() { }
    virtual void* getEventTarget() const { return const_cast<FakeStream*>(this); }
    virtual bool isReady() const { return true; }
    virtual UInt32 getSize() const { return static_cast<UInt32>(m_input.size() - m_offset); }

    FakeStream* m_peer;
    // called for each message with its code.  that's been read already.
    std::function<void(const std::string&)> m_receive;
    // in bytes per second, 0 if unlimited
    double m_bandwidth;

private:
    Stopwatch m_clock;
    double m_busyUntil;
    std::deque<std::pair<double, std::string>> m_queue;
    std::string m_input;
    size_t m_offset;
};

void
writeFile(const fs::path& path, const std::string& content)
{
    std::ofstream stream;
    barrier::open_utf8_path(stream, path, std::ios::out | std::ios::binary);
    stream << content;
}

std::string
readFile(const fs::path& path)
{
    std::ifstream stream;
    barrier::open_utf8_path(stream, path, std::ios::in | std::ios::binary);
    EXPECT_TRUE(stream.is_open()) << path.u8string();
    std::ostringstream content;
    content << stream.rdbuf();
    return content.str();
}

std::string
makeContent(size_t size)
{
    std::string content(size, '\0');
    UInt32 value = static_cast<UInt32>(size);
    for (char& c : content) {
        value = value * 1103515245 + 12345;
        c = static_cast<char>(value >> 16);
    }
    return content;
}

} // namespace

class ClipboardFileTransferTests : public ::testing::Test {
protected:
    virtual void SetUp()
    {
        m_root = fs::temp_directory_path() / ("barrier-test-" + std::to_string(
                                std::chrono::system_clock::now().time_since_epoch().count()));
        fs::create_directories(m_root / "source");
        m_cache = m_root / "cache";

        m_source.reset(new ClipboardFileTransfer(&m_events, &m_sourceStream, m_options, m_root / "unused"));
        m_destination.reset(new ClipboardFileTransfer(&m_events, &m_destinationStream, m_options, m_cache));
        connect(m_sourceStream, m_destinationStream, m_source);
        connect(m_destinationStream, m_sourceStream, m_destination);

        m_options.onPaste = false;
        m_options.maxSpeed = 0.0;
    }

    virtual void TearDown()
    {
        m_source.reset();
        m_destination.reset();
        std::error_code error;
        fs::remove_all(m_root, error);
    }

    void connect(FakeStream& stream, FakeStream& peer, std::unique_ptr<ClipboardFileTransfer>& transfer)
    {
        stream.m_peer = &peer;
        stream.m_receive = [this, &transfer](const std::string& code) {
            FakeStream& stream = (&transfer == &m_source) ? m_sourceStream : m_destinationStream;
            char buffer[4];
            stream.read(buffer, 4);
            if (code == "QCLF") {
                EXPECT_TRUE(transfer->handleRequest());
            }
            else if (code == "DCLF") {
                ++m_blocksReceived;
                EXPECT_TRUE(transfer->handleData());
            }
            else if (code == "DMMV") {
                double sent;
                stream.read(&sent, sizeof(sent));
                m_maxMouseDelay = std::max<double>(m_maxMouseDelay, m_clock.getTime() - sent);
            }
        };
    }

    // process events until the condition is met.  returns false on timeout.
    bool run(const std::function<bool()>& condition, double timeout = 10.0)
    {
        m_condition = condition;
        m_deadline = m_clock.getTime() + timeout;
        EventQueueTimer* timer = m_events.newTimer(0.001, NULL);
        m_events.adoptHandler(Event::kTimer, timer,
                              new TMethodEventJob<ClipboardFileTransferTests>(this,
                                  &ClipboardFileTransferTests::handleTimer));
        m_events.loop();
        m_events.removeHandler(Event::kTimer, timer);
        m_events.deleteTimer(timer);
        return condition();
    }

    void handleTimer(const Event&, void*)
    {
        if (m_sendMouseMotion) {
            double now = m_clock.getTime();
            std::string message = "DMMV";
            message.append(reinterpret_cast<const char*>(&now), sizeof(now));
            m_sourceStream.write(message.data(), static_cast<UInt32>(message.size()));
        }
        m_sourceStream.deliver();
        m_destinationStream.deliver();
        if (m_condition() || m_clock.getTime() > m_deadline) {
            m_events.raiseQuitEvent();
        }
    }

    // put files on the clipboard and send it to the other side
    void copy(const std::vector<fs::path>& files, ClipboardID id = kClipboardClipboard)
    {
        ClipboardFileList list;
        list.revision = "1";
        for (const fs::path& file : files) {
            list.paths.push_back(file.u8string());
        }

        Clipboard clipboard;
        clipboard.open(0);
        clipboard.add(IClipboard::kText, "text");
        clipboard.add(IClipboard::kBitmap, "bitmap");
        clipboard.add(IClipboard::kFiles, list.serialize());
        clipboard.close();

        m_source->offerFiles(id, clipboard);
        m_destination->fetchFiles(id, clipboard, [this](const Clipboard& files) {
            ++m_updates;
            m_clipboard = files;
        });
        m_received = clipboard;
    }

    bool has(const Clipboard& clipboard, IClipboard::EFormat format)
    {
        clipboard.open(0);
        bool result = clipboard.has(format);
        clipboard.close();
        return result;
    }

    ClipboardFileList getFiles()
    {
        m_clipboard.open(0);
        std::string data = m_clipboard.get(IClipboard::kFiles);
        m_clipboard.close();
        return ClipboardFileList::parse(data);
    }

    fs::path source(const std::string& path) { return m_root / "source" / fs::u8path(path); }

    TestEventQueue m_events;
    FakeStream m_sourceStream;
    FakeStream m_destinationStream;
    ClipboardFileOptions m_options;
    std::unique_ptr<ClipboardFileTransfer> m_source;
    std::unique_ptr<ClipboardFileTransfer> m_destination;
    fs::path m_root;
    fs::path m_cache;

    // clipboard after it's been received but before the files are available
    Clipboard m_received;
    // clipboard that's been passed to the callback
    Clipboard m_clipboard;
    int m_updates = 0;
    int m_blocksReceived = 0;

    Stopwatch m_clock;
    double m_deadline = 0.0;
    std::function<bool()> m_condition;
    bool m_sendMouseMotion = false;
    double m_maxMouseDelay = 0.0;
};

TEST_F(ClipboardFileTransferTests, automatic_filesAndDirectories)
{
    const std::string unicode = "\xe6\x96\x87\xe4\xbb\xb6 1.txt";
    writeFile(source(unicode), "hello");
    writeFile(source("large"), makeContent(3 * 1024 * 1024 + 17));
    writeFile(source("exact"), makeContent(64 * 1024));
    fs::create_directories(source("directory/sub/empty"));
    writeFile(source("directory/none"), "");
    writeFile(source("directory/sub/deep"), "deep");
    fs::last_write_time(source("large"), fs::file_time_type(std::chrono::seconds(1234567890)));

    copy({ source(unicode), source("large"), source("exact"), source("directory") });
    EXPECT_FALSE(has(m_received, IClipboard::kFiles));
    EXPECT_TRUE(has(m_received, IClipboard::kText));
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    EXPECT_FALSE(has(m_clipboard, IClipboard::kText));
    EXPECT_TRUE(has(m_clipboard, IClipboard::kBitmap));
    ClipboardFileList files = getFiles();
    ASSERT_EQ(4u, files.paths.size());
    fs::path directory = fs::u8path(files.paths[0]).parent_path();
    EXPECT_EQ(m_cache, directory.parent_path());
    EXPECT_EQ("hello", readFile(directory / fs::u8path(unicode)));
    EXPECT_EQ(readFile(source("large")), readFile(directory / "large"));
    EXPECT_EQ(readFile(source("exact")), readFile(directory / "exact"));
    EXPECT_EQ(0u, fs::file_size(directory / "directory/none"));
    EXPECT_TRUE(fs::is_directory(directory / "directory/sub/empty"));
    EXPECT_EQ("deep", readFile(directory / "directory/sub/deep"));
    EXPECT_EQ(fs::last_write_time(source("large")), fs::last_write_time(directory / "large"));
}

TEST_F(ClipboardFileTransferTests, automatic_manySmallFiles)
{
    fs::create_directories(source("many"));
    for (int i = 0; i < 1500; ++i) {
        writeFile(source("many") / std::to_string(i), "content " + std::to_string(i));
    }

    copy({ source("many") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }, 60.0));

    fs::path directory = fs::u8path(getFiles().paths.at(0));
    for (int i = 0; i < 1500; ++i) {
        ASSERT_EQ("content " + std::to_string(i), readFile(directory / std::to_string(i)));
    }
}

TEST_F(ClipboardFileTransferTests, automatic_sameNameInDifferentDirectories)
{
    fs::create_directories(source("a"));
    fs::create_directories(source("b"));
    writeFile(source("a/file.txt"), "first");
    writeFile(source("b/file.txt"), "second");

    copy({ source("a/file.txt"), source("b/file.txt") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    ClipboardFileList files = getFiles();
    ASSERT_EQ(2u, files.paths.size());
    EXPECT_EQ("first", readFile(fs::u8path(files.paths[0])));
    EXPECT_EQ("second", readFile(fs::u8path(files.paths[1])));
    EXPECT_EQ("file (2).txt", fs::u8path(files.paths[1]).filename().u8string());
}

TEST_F(ClipboardFileTransferTests, automatic_oldTransfersAreRemoved)
{
    writeFile(source("file"), "content");
    fs::create_directories(m_cache / "unrelated");

    for (int i = 1; i <= 6; ++i) {
        copy({ source("file") });
        ASSERT_TRUE(run([this, i]() { return m_updates == i; }));
    }

    int count = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(m_cache)) {
        (void)entry;
        ++count;
    }
    EXPECT_EQ(4 + 1, count);
    EXPECT_TRUE(fs::exists(m_cache / "unrelated"));
    EXPECT_EQ("content", readFile(fs::u8path(getFiles().paths.at(0))));
}

TEST_F(ClipboardFileTransferTests, selection_isIgnored)
{
    writeFile(source("file"), "content");

    copy({ source("file") }, kClipboardSelection);

    EXPECT_FALSE(has(m_received, IClipboard::kFiles));
    EXPECT_FALSE(run([this]() { return m_updates != 0; }, 0.2));
}

TEST_F(ClipboardFileTransferTests, limit_preventsTransfer)
{
    m_options.maxSize = 1000;
    writeFile(source("a"), makeContent(600));
    writeFile(source("b"), makeContent(401));

    copy({ source("a"), source("b") });
    EXPECT_FALSE(run([this]() { return m_updates != 0; }, 0.2));
    EXPECT_FALSE(fs::exists(m_cache));

    m_options.maxSize = 1001;
    copy({ source("a"), source("b") });
    EXPECT_TRUE(run([this]() { return m_updates == 1; }));
}

TEST_F(ClipboardFileTransferTests, limit_zeroDisablesTransfer)
{
    m_options.maxSize = 0;
    writeFile(source("file"), "");

    copy({ source("file") });

    EXPECT_FALSE(has(m_received, IClipboard::kFiles));
    EXPECT_FALSE(run([this]() { return m_updates != 0; }, 0.2));
}

TEST_F(ClipboardFileTransferTests, missingFile_nothingIsReceived)
{
    writeFile(source("file"), "content");

    copy({ source("file"), source("missing") });

    EXPECT_FALSE(run([this]() { return m_updates != 0; }, 0.2));
}

TEST_F(ClipboardFileTransferTests, automatic_superseded)
{
    m_options.maxSpeed = 1024 * 1024;
    writeFile(source("large"), makeContent(1024 * 1024));
    writeFile(source("small"), "small");

    copy({ source("large") });
    ASSERT_TRUE(run([this]() { return m_blocksReceived > 5; }));
    copy({ source("small") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    EXPECT_EQ("small", readFile(fs::u8path(getFiles().paths.at(0))));
    EXPECT_FALSE(run([this]() { return m_updates > 1; }, 0.2));
    EXPECT_LT(m_blocksReceived, 20);
}

TEST_F(ClipboardFileTransferTests, onPaste_waitsForPaste)
{
    m_options.onPaste = true;
    writeFile(source("file"), makeContent(100000));

    copy({ source("file") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    // just the list of files
    EXPECT_FALSE(run([this]() { return m_updates > 1; }, 0.2));
    EXPECT_EQ(1, m_blocksReceived);
    EXPECT_FALSE(fs::exists(m_cache));
    ClipboardFileList files = getFiles();
    EXPECT_TRUE(files.paths.empty());
    std::shared_ptr<RemoteClipboardFiles> remote = RemoteClipboardFiles::find(files.remoteID);
    ASSERT_TRUE(remote != nullptr);
    ASSERT_EQ(1u, remote->getEntries().size());
    EXPECT_EQ("file", remote->getEntries()[0].path);
    EXPECT_EQ(100000u, remote->getEntries()[0].size);

    int changes = 0;
    remote->addObserver([&changes]() { ++changes; });
    remote->start();
    ASSERT_TRUE(run([this]() { return m_updates == 2; }));

    EXPECT_EQ(RemoteClipboardFiles::kReceived, remote->getState());
    EXPECT_GT(changes, 1);
    fs::path path;
    EXPECT_EQ(100000u, remote->getReceived(0, path));
    EXPECT_EQ(readFile(source("file")), readFile(path));
    ASSERT_EQ(1u, getFiles().paths.size());
    EXPECT_EQ(remote->getList().paths, getFiles().paths);
}

TEST_F(ClipboardFileTransferTests, onPaste_continuesWhenSuperseded)
{
    m_options.onPaste = true;
    m_options.maxSpeed = 2 * 1024 * 1024;
    writeFile(source("file"), makeContent(1024 * 1024));

    copy({ source("file") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));
    std::shared_ptr<RemoteClipboardFiles> remote = RemoteClipboardFiles::find(getFiles().remoteID);
    remote->start();
    ASSERT_TRUE(run([this]() { return m_blocksReceived > 5; }));
    copy({});
    ASSERT_TRUE(run([&remote]() { return remote->getState() == RemoteClipboardFiles::kReceived; }));

    // whatever has been copied in the meantime must not be overwritten
    EXPECT_EQ(1, m_updates);
    EXPECT_EQ(readFile(source("file")), readFile(fs::u8path(remote->getList().paths.at(0))));
}

TEST_F(ClipboardFileTransferTests, onPaste_canBeRestarted)
{
    m_options.onPaste = true;
    m_options.maxSpeed = 2 * 1024 * 1024;
    writeFile(source("file"), makeContent(512 * 1024));

    copy({ source("file") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));
    std::shared_ptr<RemoteClipboardFiles> remote = RemoteClipboardFiles::find(getFiles().remoteID);
    remote->start();
    ASSERT_TRUE(run([this]() { return m_blocksReceived > 5; }));
    remote->stop();
    remote->start();
    ASSERT_TRUE(run([this]() { return m_updates == 2; }));

    EXPECT_EQ(readFile(source("file")), readFile(fs::u8path(getFiles().paths.at(0))));
}

TEST_F(ClipboardFileTransferTests, onPaste_failsWhenDisconnected)
{
    m_options.onPaste = true;
    writeFile(source("file"), "content");

    copy({ source("file") });
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));
    std::shared_ptr<RemoteClipboardFiles> remote = RemoteClipboardFiles::find(getFiles().remoteID);
    m_destination.reset();
    remote->start();

    EXPECT_EQ(RemoteClipboardFiles::kFailed, remote->getState());
}

TEST_F(ClipboardFileTransferTests, speed_isLimited)
{
    m_options.maxSpeed = 4 * 1024 * 1024;
    writeFile(source("file"), makeContent(4 * 1024 * 1024));

    copy({ source("file") });
    Stopwatch stopwatch;
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    double time = stopwatch.getTime();
    EXPECT_GT(time, 0.9);
    EXPECT_LT(time, 1.5);
}

TEST_F(ClipboardFileTransferTests, slowNetwork_mouseRemainsResponsive)
{
    // the network can't even handle the maximum speed
    m_options.maxSpeed = 100 * 1024 * 1024;
    m_sourceStream.m_bandwidth = 4 * 1024 * 1024;
    writeFile(source("file"), makeContent(8 * 1024 * 1024));

    m_sendMouseMotion = true;
    copy({ source("file") });
    Stopwatch stopwatch;
    ASSERT_TRUE(run([this]() { return m_updates == 1; }));

    double time = stopwatch.getTime();
    std::cout << "mouse delay: " << 1000.0 * m_maxMouseDelay << " ms, "
              << 8.0 / time << " MB/s" << std::endl;
    EXPECT_LT(m_maxMouseDelay, 0.1);
    // there's still no reason to waste any bandwidth
    EXPECT_LT(time, 3.0);
}
