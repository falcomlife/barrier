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

#include "platform/XWindowsClipboard.h"

//! Convert to/from lists of files
class XWindowsClipboardFilesConverter :
                public IXWindowsClipboardConverter {
public:
    enum EType {
        //! text/uri-list, understood by all kinds of applications
        kUriList,
        //! x-special/gnome-copied-files, used by many file managers
        kGnomeCopiedFiles
    };

    XWindowsClipboardFilesConverter(Display* display, EType type);
    virtual ~XWindowsClipboardFilesConverter();

    // IXWindowsClipboardConverter overrides
    virtual IClipboard::EFormat
                        getFormat() const;
    virtual Atom        getAtom() const;
    virtual int            getDataSize() const;
    virtual std::string fromIClipboard(const std::string&) const;
    virtual std::string toIClipboard(const std::string&) const;

private:
    EType                m_type;
    Atom                m_atom;
};
