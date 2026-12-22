#include "engine/transport/iocp_transport.h"

#include <QByteArray>

#include <cstring>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>

#include <mutex>
#endif

namespace aegis::engine {

#ifdef Q_OS_WIN

namespace {

std::once_flag g_wsaOnce;
int g_wsaResult = -1;
LPFN_CONNECTEX g_connectEx = nullptr;

bool ensureWinsockInternal()
{
    std::call_once(g_wsaOnce, [] {
        WSADATA data;
        g_wsaResult = WSAStartup(MAKEWORD(2, 2), &data);
        if (g_wsaResult != 0)
            return;
        SOCKET temp = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                                 WSA_FLAG_OVERLAPPED);
        if (temp == INVALID_SOCKET)
            return;
        GUID guid = WSAID_CONNECTEX;
        DWORD bytes = 0;
        LPFN_CONNECTEX fn = nullptr;
        const int rc = WSAIoctl(temp, SIO_GET_EXTENSION_FUNCTION_POINTER,
                                &guid, sizeof(guid), &fn, sizeof(fn), &bytes,
                                nullptr, nullptr);
        closesocket(temp);
        if (rc == 0)
            g_connectEx = fn;
    });
    return g_wsaResult == 0 && g_connectEx != nullptr;
}

QString setError(QString* error, const QString& text)
{
    if (error != nullptr)
        *error = text;
    return text;
}

} // namespace

bool IocpTransport::ensureInitialized(QString* error)
{
    if (ensureWinsockInternal())
        return true;
    setError(error, errorText(g_wsaResult != 0 ? g_wsaResult : WSAGetLastError()));
    return false;
}

void* IocpTransport::createCompletionPort()
{
    if (!ensureWinsockInternal())
        return nullptr;
    return CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
}

void IocpTransport::closeCompletionPort(void* port)
{
    if (port != nullptr)
        CloseHandle(static_cast<HANDLE>(port));
}

bool IocpTransport::associate(void* port, quintptr socket, void* completionKey,
                              QString* error)
{
    if (port == nullptr || socket == 0)
        return false;
    if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket),
                               static_cast<HANDLE>(port),
                               reinterpret_cast<ULONG_PTR>(completionKey), 0)
        == nullptr) {
        setError(error, errorText(WSAGetLastError()));
        return false;
    }
    return true;
}

quintptr IocpTransport::createSocket(QString* error)
{
    if (!ensureWinsockInternal()) {
        setError(error, errorText(g_wsaResult != 0 ? g_wsaResult : WSAGetLastError()));
        return 0;
    }
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                          WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        setError(error, errorText(WSAGetLastError()));
        return 0;
    }
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    return static_cast<quintptr>(s);
}

void IocpTransport::closeSocket(quintptr socket)
{
    if (socket != 0)
        closesocket(static_cast<SOCKET>(socket));
}

bool IocpTransport::connectAsync(quintptr socket, const QString& host, quint16 port,
                                 IoOverlapped* overlapped, quint32* bytesSent,
                                 QString* error)
{
    if (socket == 0 || overlapped == nullptr || g_connectEx == nullptr) {
        setError(error, QStringLiteral("IOCP ConnectEx 不可用"));
        return false;
    }
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    const QByteArray hostBytes = host.trimmed().toLatin1();
    if (hostBytes.isEmpty()) {
        setError(error, QStringLiteral("主机地址为空"));
        return false;
    }
    if (inet_pton(AF_INET, hostBytes.constData(), &addr.sin_addr) != 1) {
        addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const int rc = getaddrinfo(hostBytes.constData(), nullptr, &hints, &result);
        if (rc != 0 || result == nullptr) {
            setError(error, errorText(rc != 0 ? rc : WSAHOST_NOT_FOUND));
            return false;
        }
        addr.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
        freeaddrinfo(result);
    }

    sockaddr_in local;
    std::memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (bind(static_cast<SOCKET>(socket), reinterpret_cast<sockaddr*>(&local),
             sizeof(local)) == SOCKET_ERROR) {
        setError(error, errorText(WSAGetLastError()));
        return false;
    }

    overlapped->reset();
    BOOL ok = g_connectEx(static_cast<SOCKET>(socket),
                          reinterpret_cast<sockaddr*>(&addr), sizeof(addr),
                          nullptr, 0, reinterpret_cast<LPDWORD>(bytesSent),
                          reinterpret_cast<LPOVERLAPPED>(overlapped));
    if (!ok) {
        const int code = WSAGetLastError();
        if (code != WSA_IO_PENDING) {
            setError(error, errorText(code));
            return false;
        }
    }
    return true;
}

void IocpTransport::finishConnect(quintptr socket)
{
    if (socket == 0)
        return;
    setsockopt(static_cast<SOCKET>(socket), SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT,
               nullptr, 0);
}

bool IocpTransport::recvAsync(quintptr socket, char* buffer, int length,
                              IoOverlapped* overlapped, quint32* flags,
                              quint32* bytesReceived, QString* error)
{
    if (socket == 0 || buffer == nullptr || length <= 0 || overlapped == nullptr) {
        setError(error, QStringLiteral("WSARecv 参数无效"));
        return false;
    }
    overlapped->reset();
    WSABUF buf;
    buf.buf = buffer;
    buf.len = static_cast<ULONG>(length);
    DWORD localFlags = flags != nullptr ? static_cast<DWORD>(*flags) : 0;
    const int rc = WSARecv(static_cast<SOCKET>(socket), &buf, 1,
                           reinterpret_cast<LPDWORD>(bytesReceived), &localFlags,
                           reinterpret_cast<LPOVERLAPPED>(overlapped), nullptr);
    if (flags != nullptr)
        *flags = localFlags;
    if (rc == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        if (code != WSA_IO_PENDING) {
            setError(error, errorText(code));
            return false;
        }
    }
    return true;
}

bool IocpTransport::sendAsync(quintptr socket, const char* data, int length,
                              IoOverlapped* overlapped, quint32* bytesSent,
                              QString* error)
{
    if (socket == 0 || data == nullptr || length <= 0 || overlapped == nullptr) {
        setError(error, QStringLiteral("WSASend 参数无效"));
        return false;
    }
    overlapped->reset();
    WSABUF buf;
    buf.buf = const_cast<char*>(data);
    buf.len = static_cast<ULONG>(length);
    const int rc = WSASend(static_cast<SOCKET>(socket), &buf, 1,
                           reinterpret_cast<LPDWORD>(bytesSent), 0,
                           reinterpret_cast<LPOVERLAPPED>(overlapped), nullptr);
    if (rc == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        if (code != WSA_IO_PENDING) {
            setError(error, errorText(code));
            return false;
        }
    }
    return true;
}

void IocpTransport::cancelIo(quintptr socket)
{
    if (socket != 0)
        CancelIoEx(reinterpret_cast<HANDLE>(socket), nullptr);
}

bool IocpTransport::overlappedResult(quintptr socket, void* overlapped,
                                     quint32* bytes, int* error)
{
    DWORD transferred = 0;
    if (socket != 0 && overlapped != nullptr) {
        const BOOL ok = GetOverlappedResult(reinterpret_cast<HANDLE>(socket),
                                            static_cast<LPOVERLAPPED>(overlapped),
                                            &transferred, TRUE);
        if (bytes != nullptr)
            *bytes = static_cast<quint32>(transferred);
        if (ok)
            return true;
        if (error != nullptr)
            *error = WSAGetLastError();
        return false;
    }
    if (bytes != nullptr)
        *bytes = 0;
    if (error != nullptr)
        *error = ERROR_INVALID_HANDLE;
    return false;
}

int IocpTransport::poll(void* port, IocpCompletion* out, int maxCount, int timeoutMs)
{
    if (port == nullptr || out == nullptr || maxCount <= 0)
        return -1;
    OVERLAPPED_ENTRY entries[64];
    const int capacity = qMin(maxCount, 64);
    ULONG count = 0;
    const BOOL ok = GetQueuedCompletionStatusEx(static_cast<HANDLE>(port),
                                                entries, static_cast<ULONG>(capacity),
                                                &count, static_cast<DWORD>(timeoutMs),
                                                FALSE);
    if (!ok) {
        const DWORD code = GetLastError();
        if (code == WAIT_TIMEOUT)
            return 0;
        return -1;
    }
    for (ULONG i = 0; i < count; ++i) {
        out[i].key = reinterpret_cast<void*>(entries[i].lpCompletionKey);
        out[i].overlapped = entries[i].lpOverlapped;
        out[i].bytes = static_cast<quint32>(entries[i].dwNumberOfBytesTransferred);
    }
    return static_cast<int>(count);
}

bool IocpTransport::postWake(void* port, void* key)
{
    if (port == nullptr)
        return false;
    return PostQueuedCompletionStatus(static_cast<HANDLE>(port), 0,
                                      reinterpret_cast<ULONG_PTR>(key), nullptr)
        != FALSE;
}

QString IocpTransport::errorText(int code)
{
    if (code == 0)
        return QStringLiteral("未知错误");
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(code), 0, reinterpret_cast<LPWSTR>(&buffer),
        0, nullptr);
    QString text;
    if (length > 0 && buffer != nullptr)
        text = QString::fromWCharArray(buffer, static_cast<int>(length)).trimmed();
    if (buffer != nullptr)
        LocalFree(buffer);
    if (text.isEmpty())
        text = QStringLiteral("错误码 %1").arg(code);
    return text;
}

#else // !Q_OS_WIN

bool IocpTransport::ensureInitialized(QString* error)
{
    if (error != nullptr)
        *error = QStringLiteral("IOCP 仅支持 Windows");
    return false;
}

void* IocpTransport::createCompletionPort() { return nullptr; }
void IocpTransport::closeCompletionPort(void*) {}
bool IocpTransport::associate(void*, quintptr, void*, QString*) { return false; }
quintptr IocpTransport::createSocket(QString*) { return 0; }
void IocpTransport::closeSocket(quintptr) {}
bool IocpTransport::connectAsync(quintptr, const QString&, quint16, IoOverlapped*,
                                 quint32*, QString*) { return false; }
void IocpTransport::finishConnect(quintptr) {}
bool IocpTransport::recvAsync(quintptr, char*, int, IoOverlapped*, quint32*,
                              quint32*, QString*) { return false; }
bool IocpTransport::sendAsync(quintptr, const char*, int, IoOverlapped*, quint32*,
                              QString*) { return false; }
void IocpTransport::cancelIo(quintptr) {}
bool IocpTransport::overlappedResult(quintptr, void*, quint32*, int*)
{
    return false;
}
int IocpTransport::poll(void*, IocpCompletion*, int, int) { return -1; }
bool IocpTransport::postWake(void*, void*) { return false; }
QString IocpTransport::errorText(int code)
{
    return QStringLiteral("错误码 %1").arg(code);
}

#endif

} // namespace aegis::engine
