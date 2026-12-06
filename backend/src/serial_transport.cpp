#include "model_transport.h"
#include <algorithm>
#include <stdexcept>
#include <system_error>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif
namespace elevsafe::model
{
bool validComPort(std::string_view port)
{
    if (port.starts_with("\\\\.\\"))
        port.remove_prefix(4);
    return port.starts_with("COM") && port.size() > 3 && port.size() <= 8 && port[3] != '0' &&
           port.substr(3).find_first_not_of("0123456789") == std::string_view::npos;
}
#ifdef _WIN32
namespace
{
void fail(const char *stage)
{
    throw std::system_error(int(GetLastError()), std::system_category(), stage);
}
class Serial final : public Transport
{
    std::string path_;
    HANDLE port_ = INVALID_HANDLE_VALUE, event_ = nullptr;
    DWORD transfer(bool writing, void *data, DWORD size, DWORD timeout)
    {
        OVERLAPPED op{};
        op.hEvent = event_;
        ResetEvent(event_);
        DWORD count = 0;
        BOOL ok = writing ? WriteFile(port_, data, size, &count, &op) : ReadFile(port_, data, size, &count, &op);
        if (ok)
            return count;
        if (GetLastError() != ERROR_IO_PENDING)
            fail(writing ? "WriteFile" : "ReadFile");
        const auto wait = WaitForSingleObject(event_, timeout);
        if (wait != WAIT_OBJECT_0)
        {
            CancelIoEx(port_, &op);
            // Drain before the stack-owned OVERLAPPED or caller buffer expires.
            if (!GetOverlappedResult(port_, &op, &count, TRUE))
            {
                if (!writing && wait == WAIT_TIMEOUT && GetLastError() == ERROR_OPERATION_ABORTED)
                    return 0;
                fail("serial cancel/drain");
            }
            if (wait != WAIT_TIMEOUT)
                throw std::runtime_error("serial event wait failed");
            return count;
        }
        if (!GetOverlappedResult(port_, &op, &count, FALSE))
            fail("serial completion");
        return count;
    }

  public:
    explicit Serial(std::string port) : path_(port.starts_with("COM") ? "\\\\.\\" + port : port)
    {
    }
    ~Serial()
    {
        close();
    }
    void close() noexcept override
    {
        if (port_ != INVALID_HANDLE_VALUE)
        {
            CancelIoEx(port_, nullptr);
            CloseHandle(port_);
            port_ = INVALID_HANDLE_VALUE;
        }
        if (event_)
        {
            CloseHandle(event_);
            event_ = nullptr;
        }
    }
    void open(Millis) override
    {
        close();
        port_ = CreateFileA(path_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, nullptr);
        if (port_ == INVALID_HANDLE_VALUE)
            fail("open COM");
        event_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!event_)
            fail("serial event");
        DCB d{};
        d.DCBlength = sizeof(d);
        if (!GetCommState(port_, &d))
            fail("GetCommState");
        d.BaudRate = CBR_115200;
        d.ByteSize = 8;
        d.Parity = NOPARITY;
        d.StopBits = ONESTOPBIT;
        d.fBinary = TRUE;
        d.fParity = FALSE;
        d.fOutxCtsFlow = FALSE;
        d.fOutxDsrFlow = FALSE;
        d.fDsrSensitivity = FALSE;
        d.fOutX = FALSE;
        d.fInX = FALSE;
        d.fAbortOnError = FALSE;
        d.fNull = FALSE;
        d.fErrorChar = FALSE;
        d.fDtrControl = DTR_CONTROL_DISABLE;
        d.fRtsControl = RTS_CONTROL_DISABLE;
        if (!SetCommState(port_, &d))
            fail("SetCommState");
        COMMTIMEOUTS t{};
        t.ReadIntervalTimeout = MAXDWORD;
        t.WriteTotalTimeoutConstant = 100;
        if (!SetCommTimeouts(port_, &t) || !PurgeComm(port_, PURGE_RXCLEAR | PURGE_TXCLEAR))
            fail("COM configuration");
    }
    void write(std::string_view bytes, Millis) override
    {
        const auto deadline = GetTickCount64() + 100;
        while (!bytes.empty())
        {
            const auto now = GetTickCount64();
            if (now >= deadline)
                throw std::runtime_error("COM write deadline");
            auto n = transfer(true, const_cast<char *>(bytes.data()), DWORD(bytes.size()), DWORD(deadline - now));
            if (!n)
                throw std::runtime_error("COM write timeout");
            bytes.remove_prefix(n);
        }
    }
    std::size_t read(std::span<char> dst, Millis) override
    {
        return transfer(false, dst.data(), DWORD(dst.size()), 10);
    }
};
} // namespace
#endif
std::unique_ptr<Transport> serialTransport(std::string port)
{
    if (!validComPort(port))
        throw std::invalid_argument("expected COM port, e.g. COM3");
#ifdef _WIN32
    return std::make_unique<Serial>(std::move(port));
#else
    throw std::runtime_error("model serial requires Windows");
#endif
}
} // namespace elevsafe::model
