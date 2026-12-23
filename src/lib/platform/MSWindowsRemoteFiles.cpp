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

#include "platform/MSWindowsRemoteFiles.h"

#include "common/win32/encoding_utilities.h"
#include "mt/Thread.h"
#include "base/Log.h"

#include <ole2.h>
#include <sddl.h>
#include <ShlObj.h>
#include <shldisp.h>

#include <atomic>

namespace {

// messages for our thread
const UINT kMsgSetClipboard = WM_APP + 1;

// how long to wait for the thread to do its job (in milliseconds)
const DWORD kTimeout = 5000;

UINT
getDescriptorFormat()
{
    static const UINT s_format = RegisterClipboardFormat(CFSTR_FILEDESCRIPTORW);
    return s_format;
}

UINT
getContentsFormat()
{
    static const UINT s_format = RegisterClipboardFormat(CFSTR_FILECONTENTS);
    return s_format;
}

UINT
getDropEffectFormat()
{
    static const UINT s_format = RegisterClipboardFormat(CFSTR_PREFERREDDROPEFFECT);
    return s_format;
}

HGLOBAL
copyToGlobal(const void* data, size_t size)
{
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, size);
    if (global != NULL) {
        void* dst = GlobalLock(global);
        if (dst == NULL) {
            GlobalFree(global);
            return NULL;
        }
        memcpy(dst, data, size);
        GlobalUnlock(global);
    }
    return global;
}

// path relative to the paste target the way windows likes it.  returns an
// empty path if it's too long.
std::vector<WCHAR>
getRelativePath(const ClipboardFileEntry& entry)
{
    std::string path;
    for (const std::string& name : splitClipboardFilePath(entry.path)) {
        path += (path.empty() ? "" : "\\") + makeWindowsFileName(name);
    }
    std::vector<WCHAR> result = utf8_to_win_char(path);
    if (result.size() > MAX_PATH) {
        result.clear();
    }
    return result;
}

//! Provides the contents of a single file while it's arriving
class RemoteFileStream : public IStream {
public:
    RemoteFileStream(const std::shared_ptr<RemoteClipboardFiles>& files, size_t entry) :
        m_references(1),
        m_files(files),
        m_entry(entry),
        m_size(files->getEntries()[entry].size),
        m_offset(0),
        m_file(INVALID_HANDLE_VALUE),
        // the observer might still be running when we're destroyed
        m_changed(CreateEventW(NULL, FALSE, FALSE, NULL), CloseHandle)
    {
        std::shared_ptr<void> changed = m_changed;
        m_observer = m_files->addObserver([changed]() { SetEvent(changed.get()); });
    }

    virtual ~RemoteFileStream()
    {
        m_files->removeObserver(m_observer);
        if (m_file != INVALID_HANDLE_VALUE) {
            CloseHandle(m_file);
        }
    }

    // IUnknown
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object)
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ISequentialStream) ||
            iid == __uuidof(IStream)) {
            *object = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        *object = NULL;
        return E_NOINTERFACE;
    }

    virtual ULONG STDMETHODCALLTYPE AddRef() { return ++m_references; }

    virtual ULONG STDMETHODCALLTYPE Release()
    {
        ULONG references = --m_references;
        if (references == 0) {
            delete this;
        }
        return references;
    }

    // ISequentialStream
    virtual HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG size, ULONG* sizeRead)
    {
        ULONG dummy;
        if (sizeRead == NULL) {
            sizeRead = &dummy;
        }
        *sizeRead = 0;
        if (m_offset >= m_size) {
            return S_FALSE;
        }

        barrier::fs::path path;
        std::uint64_t received;
        for (;;) {
            // the order matters since these can change at any time
            const RemoteClipboardFiles::EState state = m_files->getState();
            received = m_files->getReceived(m_entry, path);
            if (received > m_offset) {
                break;
            }
            if (state != RemoteClipboardFiles::kReceiving) {
                return STG_E_READFAULT;
            }

            // unlike other functions this one handles incoming calls.  that's
            // vital since the main thread has to wait for us if it changes the
            // clipboard, and it can't receive any data while it's waiting.
            HANDLE changed = m_changed.get();
            DWORD index;
            CoWaitForMultipleHandles(0, 1000, 1, &changed, &index);
        }

        if (m_file == INVALID_HANDLE_VALUE) {
            m_file = CreateFileW(path.native().c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (m_file == INVALID_HANDLE_VALUE) {
                return STG_E_READFAULT;
            }
        }
        LARGE_INTEGER offset;
        offset.QuadPart = static_cast<LONGLONG>(m_offset);
        const ULONG available = (received - m_offset < size) ?
                                static_cast<ULONG>(received - m_offset) : size;
        if (!SetFilePointerEx(m_file, offset, NULL, FILE_BEGIN) ||
            !ReadFile(m_file, buffer, available, sizeRead, NULL) || *sizeRead == 0) {
            return STG_E_READFAULT;
        }
        m_offset += *sizeRead;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) { return STG_E_ACCESSDENIED; }

    // IStream
    virtual HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* position)
    {
        LONGLONG offset = move.QuadPart;
        if (origin == STREAM_SEEK_CUR) {
            offset += static_cast<LONGLONG>(m_offset);
        }
        else if (origin == STREAM_SEEK_END) {
            offset += static_cast<LONGLONG>(m_size);
        }
        else if (origin != STREAM_SEEK_SET) {
            return STG_E_INVALIDFUNCTION;
        }
        if (offset < 0) {
            return STG_E_INVALIDFUNCTION;
        }
        m_offset = static_cast<std::uint64_t>(offset);
        if (position != NULL) {
            position->QuadPart = m_offset;
        }
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD)
    {
        if (stat == NULL) {
            return STG_E_INVALIDPOINTER;
        }
        ZeroMemory(stat, sizeof(*stat));
        stat->type            = STGTY_STREAM;
        stat->cbSize.QuadPart = m_size;
        stat->grfMode         = STGM_READ;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) { return STG_E_ACCESSDENIED; }
    virtual HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) { return E_NOTIMPL; }
    virtual HRESULT STDMETHODCALLTYPE Commit(DWORD) { return S_OK; }
    virtual HRESULT STDMETHODCALLTYPE Revert() { return S_OK; }
    virtual HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) { return STG_E_INVALIDFUNCTION; }
    virtual HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) { return STG_E_INVALIDFUNCTION; }
    virtual HRESULT STDMETHODCALLTYPE Clone(IStream**) { return E_NOTIMPL; }

private:
    std::atomic<ULONG> m_references;
    std::shared_ptr<RemoteClipboardFiles> m_files;
    size_t m_entry;
    std::uint64_t m_size;
    std::uint64_t m_offset;
    HANDLE m_file;
    std::shared_ptr<void> m_changed;
    UInt32 m_observer;
};

//! Provides the files to other applications
class RemoteFilesDataObject : public IDataObject, public IDataObjectAsyncCapability {
public:
    RemoteFilesDataObject(const std::shared_ptr<RemoteClipboardFiles>& files,
                          const MSWindowsRemoteFiles::Formats& otherFormats) :
        m_references(1), m_files(files), m_otherFormats(otherFormats), m_busy(FALSE) { }

    virtual ~RemoteFilesDataObject() { }

    // IUnknown
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object)
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDataObject)) {
            *object = static_cast<IDataObject*>(this);
        }
        else if (iid == __uuidof(IDataObjectAsyncCapability)) {
            // explorer copies the files in the background if this is available
            *object = static_cast<IDataObjectAsyncCapability*>(this);
        }
        else {
            *object = NULL;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    virtual ULONG STDMETHODCALLTYPE AddRef() { return ++m_references; }

    virtual ULONG STDMETHODCALLTYPE Release()
    {
        ULONG references = --m_references;
        if (references == 0) {
            delete this;
        }
        return references;
    }

    // IDataObject
    virtual HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium)
    {
        HRESULT result = QueryGetData(format);
        if (result != S_OK) {
            return result;
        }

        ZeroMemory(medium, sizeof(*medium));
        if (format->cfFormat == getContentsFormat()) {
            const ClipboardFileEntries& entries = m_files->getEntries();
            if (format->lindex < 0 || static_cast<size_t>(format->lindex) >= entries.size() ||
                entries[format->lindex].isDirectory()) {
                return DV_E_LINDEX;
            }
            m_files->start();
            medium->tymed = TYMED_ISTREAM;
            medium->pstm  = new RemoteFileStream(m_files, format->lindex);
            return S_OK;
        }

        medium->tymed = TYMED_HGLOBAL;
        if (format->cfFormat == getDescriptorFormat()) {
            medium->hGlobal = createDescriptor();
        }
        else if (format->cfFormat == getDropEffectFormat()) {
            const DWORD effect = DROPEFFECT_COPY;
            medium->hGlobal = copyToGlobal(&effect, sizeof(effect));
        }
        else {
            for (const auto& other : m_otherFormats) {
                if (other.first == format->cfFormat) {
                    medium->hGlobal = copyToGlobal(other.second.data(), other.second.size());
                }
            }
        }
        return medium->hGlobal != NULL ? S_OK : E_OUTOFMEMORY;
    }

    virtual HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) { return E_NOTIMPL; }

    virtual HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format)
    {
        HRESULT result = DV_E_FORMATETC;
        for (const FORMATETC& available : getFormats()) {
            if (available.cfFormat == format->cfFormat) {
                if ((available.tymed & format->tymed) != 0) {
                    return S_OK;
                }
                result = DV_E_TYMED;
            }
        }
        return result;
    }

    virtual HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* result)
    {
        result->ptd = NULL;
        return DATA_S_SAMEFORMATETC;
    }

    virtual HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) { return E_NOTIMPL; }

    virtual HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** result)
    {
        if (direction != DATADIR_GET) {
            *result = NULL;
            return E_NOTIMPL;
        }
        std::vector<FORMATETC> formats = getFormats();
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(formats.size()), formats.data(), result);
    }

    virtual HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) { return OLE_E_ADVISENOTSUPPORTED; }
    virtual HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) { return OLE_E_ADVISENOTSUPPORTED; }
    virtual HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) { return OLE_E_ADVISENOTSUPPORTED; }

    // IDataObjectAsyncCapability
    virtual HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL) { return S_OK; }

    virtual HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL* isAsync)
    {
        *isAsync = VARIANT_TRUE;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx*)
    {
        m_busy = TRUE;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE InOperation(BOOL* isBusy)
    {
        *isBusy = m_busy;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE EndOperation(HRESULT result, IBindCtx*, DWORD)
    {
        m_busy = FALSE;
        if (FAILED(result)) {
            // most likely because the user has pressed the cancel button
            m_files->stop();
        }
        return S_OK;
    }

private:
    std::vector<FORMATETC> getFormats() const
    {
        std::vector<FORMATETC> formats;
        auto add = [&formats](UINT format, DWORD tymed) {
            FORMATETC etc = { static_cast<CLIPFORMAT>(format), NULL, DVASPECT_CONTENT, -1, tymed };
            formats.push_back(etc);
        };
        add(getDescriptorFormat(), TYMED_HGLOBAL);
        add(getContentsFormat(), TYMED_ISTREAM);
        add(getDropEffectFormat(), TYMED_HGLOBAL);
        for (const auto& other : m_otherFormats) {
            add(other.first, TYMED_HGLOBAL);
        }
        return formats;
    }

    HGLOBAL createDescriptor() const
    {
        const ClipboardFileEntries& entries = m_files->getEntries();
        const size_t size = sizeof(FILEGROUPDESCRIPTORW) +
                                (entries.size() - 1) * sizeof(FILEDESCRIPTORW);
        HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
        if (global == NULL) {
            return NULL;
        }
        FILEGROUPDESCRIPTORW* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(global));
        if (group == NULL) {
            GlobalFree(global);
            return NULL;
        }

        group->cItems = static_cast<UINT>(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            FILEDESCRIPTORW& file = group->fgd[i];
            file.dwFlags = FD_ATTRIBUTES | FD_WRITESTIME | FD_PROGRESSUI;
            file.dwFileAttributes = entries[i].isDirectory() ?
                                FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            if (!entries[i].isDirectory()) {
                file.dwFlags      |= FD_FILESIZE;
                file.nFileSizeHigh = static_cast<DWORD>(entries[i].size >> 32);
                file.nFileSizeLow  = static_cast<DWORD>(entries[i].size);
            }

            // from seconds since 1970 to 100 nanoseconds since 1601
            ULARGE_INTEGER time;
            time.QuadPart = static_cast<ULONGLONG>(
                                (entries[i].modified + 11644473600ll) * 10000000ll);
            file.ftLastWriteTime.dwLowDateTime  = time.LowPart;
            file.ftLastWriteTime.dwHighDateTime = time.HighPart;

            std::vector<WCHAR> path = getRelativePath(entries[i]);
            memcpy(file.cFileName, path.data(), path.size() * sizeof(WCHAR));
        }
        GlobalUnlock(global);
        return global;
    }

private:
    std::atomic<ULONG> m_references;
    std::shared_ptr<RemoteClipboardFiles> m_files;
    MSWindowsRemoteFiles::Formats m_otherFormats;
    BOOL m_busy;
};

} // namespace

//
// MSWindowsRemoteFiles
//

struct MSWindowsRemoteFiles::Job {
    std::shared_ptr<RemoteClipboardFiles> files;
    Formats otherFormats;
    std::shared_ptr<void> done;
    bool success;
};

MSWindowsRemoteFiles::MSWindowsRemoteFiles() :
    m_threadID(0),
    m_ready(CreateEventW(NULL, TRUE, FALSE, NULL)),
    m_window(NULL),
    m_current(NULL)
{
    m_thread.reset(new Thread([this]() { threadFunc(); }));
    WaitForSingleObject(m_ready, INFINITE);
}

MSWindowsRemoteFiles::~MSWindowsRemoteFiles()
{
    PostThreadMessageW(m_threadID, WM_QUIT, 0, 0);
    m_thread->wait(kTimeout / 1000.0);
    CloseHandle(m_ready);
}

void
MSWindowsRemoteFiles::allowAccess()
{
    // grant local access (3) to interactively logged on users, the system and
    // administrators, provided that they have at least a medium integrity
    // level, which is what ordinary applications have.
    const char* const s_access = "O:BAG:BAD:(A;;3;;;IU)(A;;3;;;SY)(A;;3;;;BA)S:(ML;;NX;;;ME)";

    PSECURITY_DESCRIPTOR descriptor = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(s_access, SDDL_REVISION_1,
                                &descriptor, NULL)) {
        LOG((CLOG_WARN "failed to create security descriptor: %d", GetLastError()));
        return;
    }

    // COM only accepts descriptors in absolute format
    DWORD size = 0, daclSize = 0, saclSize = 0, ownerSize = 0, groupSize = 0;
    MakeAbsoluteSD(descriptor, NULL, &size, NULL, &daclSize, NULL, &saclSize,
                                NULL, &ownerSize, NULL, &groupSize);
    std::vector<char> absolute(size), dacl(daclSize), sacl(saclSize), owner(ownerSize), group(groupSize);
    HRESULT result = E_FAIL;
    if (MakeAbsoluteSD(descriptor, absolute.data(), &size,
                                reinterpret_cast<PACL>(dacl.data()), &daclSize,
                                reinterpret_cast<PACL>(sacl.data()), &saclSize,
                                owner.data(), &ownerSize, group.data(), &groupSize)) {
        result = CoInitializeSecurity(absolute.data(), -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT,
                                RPC_C_IMP_LEVEL_IDENTIFY, NULL, EOAC_NONE, NULL);
    }
    LocalFree(descriptor);
    if (FAILED(result)) {
        LOG((CLOG_WARN "failed to allow access to files on the clipboard: 0x%08x", (unsigned)result));
    }
}

bool
MSWindowsRemoteFiles::setClipboard(const std::shared_ptr<RemoteClipboardFiles>& files,
                                   const Formats& otherFormats)
{
    for (const ClipboardFileEntry& entry : files->getEntries()) {
        if (getRelativePath(entry).empty()) {
            LOG((CLOG_INFO "the path of \"%s\" is too long", entry.path.c_str()));
            return false;
        }
    }

    auto job = std::make_shared<Job>();
    job->files        = files;
    job->otherFormats = otherFormats;
    job->done.reset(CreateEventW(NULL, TRUE, FALSE, NULL), CloseHandle);
    job->success      = false;

    // this kind of message is even handled while the thread is waiting for the
    // data of another file, which won't arrive until we're done here.  the
    // receiver deletes the pointer.
    auto message = new std::shared_ptr<Job>(job);
    if (!SendNotifyMessageW(m_window, kMsgSetClipboard, 0, reinterpret_cast<LPARAM>(message))) {
        delete message;
        return false;
    }

    // changing the clipboard involves messages to our windows since we're
    // interested in its contents and might even be its owner.  so we have to
    // handle these while we're waiting.
    HANDLE done = job->done.get();
    const DWORD start = GetTickCount();
    for (;;) {
        const DWORD elapsed = GetTickCount() - start;
        const DWORD result  = MsgWaitForMultipleObjects(1, &done, FALSE,
                                elapsed < kTimeout ? kTimeout - elapsed : 0, QS_SENDMESSAGE);
        if (result == WAIT_OBJECT_0) {
            return job->success;
        }
        if (result != WAIT_OBJECT_0 + 1) {
            LOG((CLOG_WARN "timeout while changing the clipboard"));
            return false;
        }
        MSG msg;
        PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }
}

bool
MSWindowsRemoteFiles::hasVirtualFiles()
{
    return IsClipboardFormatAvailable(getDescriptorFormat()) != 0;
}

IDataObject*
MSWindowsRemoteFiles::createDataObject(const std::shared_ptr<RemoteClipboardFiles>& files,
                                       const Formats& otherFormats)
{
    return new RemoteFilesDataObject(files, otherFormats);
}

void
MSWindowsRemoteFiles::threadFunc()
{
    OleInitialize(NULL);

    WNDCLASSW windowClass;
    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.lpfnWndProc   = &MSWindowsRemoteFiles::wndProc;
    windowClass.hInstance     = GetModuleHandleW(NULL);
    windowClass.lpszClassName = L"BarrierRemoteFiles";
    RegisterClassW(&windowClass);
    m_window = CreateWindowExW(0, windowClass.lpszClassName, NULL, 0, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, windowClass.hInstance, NULL);
    SetWindowLongPtrW(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    m_threadID = GetCurrentThreadId();
    SetEvent(m_ready);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // the files aren't available anymore
    if (m_current != NULL) {
        if (OleIsCurrentClipboard(m_current) == S_OK) {
            OleSetClipboard(NULL);
        }
        m_current->Release();
    }
    DestroyWindow(m_window);
    OleUninitialize();
}

LRESULT CALLBACK
MSWindowsRemoteFiles::wndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message != kMsgSetClipboard) {
        return DefWindowProcW(window, message, wParam, lParam);
    }

    MSWindowsRemoteFiles* self = reinterpret_cast<MSWindowsRemoteFiles*>(
                                GetWindowLongPtrW(window, GWLP_USERDATA));
    std::unique_ptr<std::shared_ptr<Job>> param(reinterpret_cast<std::shared_ptr<Job>*>(lParam));
    std::shared_ptr<Job> job = *param;
    IDataObject* object = createDataObject(job->files, job->otherFormats);

    // someone else might be using the clipboard right now
    HRESULT result = OleSetClipboard(object);
    for (int i = 0; i < 10 && FAILED(result); ++i) {
        Sleep(20);
        result = OleSetClipboard(object);
    }
    if (SUCCEEDED(result)) {
        if (self->m_current != NULL) {
            self->m_current->Release();
        }
        self->m_current = object;
    }
    else {
        LOG((CLOG_WARN "failed to put files on clipboard: 0x%08x", (unsigned)result));
        object->Release();
    }
    job->success = SUCCEEDED(result);
    SetEvent(job->done.get());
    return 0;
}
