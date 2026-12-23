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

#include "server/ClientProxy1_7.h"

#include "server/Server.h"
#include "barrier/protocol_types.h"
#include "common/DataDirectories.h"

#include <cstring>

//
// ClientProxy1_7
//

ClientProxy1_7::ClientProxy1_7(const std::string& name, barrier::IStream* stream, Server* server,
                               IEventQueue* events) :
    ClientProxy1_6(name, stream, server, events),
    m_clipboardFiles(events, stream, server->getClipboardFileOptions(),
                     barrier::DataDirectories::profile() / "clipboard")
{
    // do nothing
}

ClientProxy1_7::~ClientProxy1_7()
{
    // do nothing
}

void
ClientProxy1_7::grabClipboard(ClipboardID id)
{
    // the files we've got from the client have been superseded
    m_clipboardFiles.cancelFetch(id);
    ClientProxy1_6::grabClipboard(id);
}

bool
ClientProxy1_7::parseMessage(const UInt8* code)
{
    if (memcmp(code, kMsgQClipboardFile, 4) == 0) {
        return m_clipboardFiles.handleRequest();
    }
    else if (memcmp(code, kMsgDClipboardFile, 4) == 0) {
        return m_clipboardFiles.handleData();
    }
    return ClientProxy1_6::parseMessage(code);
}

void
ClientProxy1_7::prepareSentClipboard(ClipboardID id, Clipboard& clipboard)
{
    m_clipboardFiles.offerFiles(id, clipboard);
}

void
ClientProxy1_7::handleReceivedClipboard(ClipboardID id, Clipboard& clipboard)
{
    // when the files are ready it's as if the client had sent its clipboard
    // once more, this time including the files
    m_clipboardFiles.fetchFiles(id, clipboard, [this, id](const Clipboard& files) {
        Clipboard::copy(&m_clipboard[id].m_clipboard, &files);
        sendClipboardChangedEvent(id);
    });
}
