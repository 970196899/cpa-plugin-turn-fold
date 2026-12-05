#include "local_http.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include "sha256.hpp"

namespace xctf {

namespace {

std::atomic<int> g_active_winhttp_handles{0};

// Secure byte buffer that zeroes old storage before freeing on every growth or destruction.
class SecureByteBuffer {
public:
    SecureByteBuffer() = default;
    ~SecureByteBuffer() noexcept { reset(); }
    SecureByteBuffer(const SecureByteBuffer&) = delete;
    SecureByteBuffer& operator=(const SecureByteBuffer&) = delete;

    void append(const char* src, size_t n) {
        if (!src || n == 0) return;
        if (size_ + n > cap_) {
            size_t new_cap = cap_ == 0 ? 4096 : cap_ * 2;
            while (new_cap < size_ + n) {
                new_cap *= 2;
            }
            char* next = new char[new_cap];
            if (data_ && size_ > 0) {
                std::memcpy(next, data_, size_);
            }
            if (data_) {
                secure_zero(data_, cap_);
                delete[] data_;
            }
            data_ = next;
            cap_ = new_cap;
        }
        std::memcpy(data_ + size_, src, n);
        size_ += n;
    }

    std::string extract_string_and_zero() {
        std::string out;
        if (data_ && size_ > 0) {
            out.assign(data_, size_);
        }
        reset();
        return out;
    }

    void reset() noexcept {
        if (data_) {
            secure_zero(data_, cap_);
            delete[] data_;
            data_ = nullptr;
        }
        size_ = 0;
        cap_ = 0;
    }

private:
    char* data_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], needed);
    return out;
}

struct AsyncRequestContext {
    HANDLE step_event = nullptr;
    HANDLE closing_event = nullptr;
    std::atomic<DWORD> last_status{0};
    std::atomic<DWORD> data_available{0};
    std::atomic<DWORD> bytes_read{0};
    std::atomic<DWORD> async_error{0};
    std::atomic<bool> failed{false};

    ~AsyncRequestContext() noexcept {
        if (step_event) {
            CloseHandle(step_event);
            step_event = nullptr;
        }
        if (closing_event) {
            CloseHandle(closing_event);
            closing_event = nullptr;
        }
    }
};

// Exception-safe RAII guard ensuring strict WinHTTP async teardown order on every exit/throw path:
// 1. Close hRequest
// 2. If callback_installed, wait for WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING (hClosingEvent)
// 3. Close hConnect, then hSession
// 4. Zero & clear read_chunk (guaranteed AFTER HANDLE_CLOSING so WinHTTP can never write freed memory)
// 5. Destroy AsyncRequestContext last (zero UAF risk even under bad_alloc unwinding)
struct AsyncWinHttpGuard {
    std::unique_ptr<AsyncRequestContext> ctx;
    std::vector<char> read_chunk;
    HINTERNET hSession = nullptr;
    HINTERNET hConnect = nullptr;
    HINTERNET hRequest = nullptr;
    bool callback_installed = false;

    AsyncWinHttpGuard() : ctx(std::make_unique<AsyncRequestContext>()) {}
    ~AsyncWinHttpGuard() noexcept { close_all(); }

    AsyncWinHttpGuard(const AsyncWinHttpGuard&) = delete;
    AsyncWinHttpGuard& operator=(const AsyncWinHttpGuard&) = delete;

    void close_all() noexcept {
        if (hRequest) {
            WinHttpCloseHandle(hRequest);
            hRequest = nullptr;
            g_active_winhttp_handles.fetch_sub(1, std::memory_order_relaxed);
            if (callback_installed && ctx && ctx->closing_event) {
                WaitForSingleObject(ctx->closing_event, INFINITE);
            }
        }
        if (hConnect) {
            WinHttpCloseHandle(hConnect);
            hConnect = nullptr;
            g_active_winhttp_handles.fetch_sub(1, std::memory_order_relaxed);
        }
        if (hSession) {
            WinHttpCloseHandle(hSession);
            hSession = nullptr;
            g_active_winhttp_handles.fetch_sub(1, std::memory_order_relaxed);
        }
        if (!read_chunk.empty()) {
            secure_zero(read_chunk.data(), read_chunk.size());
            read_chunk.clear();
        }
    }
};

void CALLBACK winhttp_status_callback(HINTERNET,
                                      DWORD_PTR dwContext,
                                      DWORD dwInternetStatus,
                                      LPVOID lpvStatusInformation,
                                      DWORD dwStatusInformationLength) {
    auto* ctx = reinterpret_cast<AsyncRequestContext*>(dwContext);
    if (!ctx) return;

    switch (dwInternetStatus) {
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            if (ctx->closing_event) {
                SetEvent(ctx->closing_event);
            }
            return;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            ctx->last_status.store(dwInternetStatus, std::memory_order_release);
            if (ctx->step_event) SetEvent(ctx->step_event);
            return;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(DWORD)) {
                ctx->data_available.store(*static_cast<const DWORD*>(lpvStatusInformation),
                                          std::memory_order_release);
            } else {
                ctx->data_available.store(0, std::memory_order_release);
            }
            ctx->last_status.store(dwInternetStatus, std::memory_order_release);
            if (ctx->step_event) SetEvent(ctx->step_event);
            return;
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            ctx->bytes_read.store(dwStatusInformationLength, std::memory_order_release);
            ctx->last_status.store(dwInternetStatus, std::memory_order_release);
            if (ctx->step_event) SetEvent(ctx->step_event);
            return;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            DWORD err_code = ERROR_WINHTTP_INTERNAL_ERROR;
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_ASYNC_RESULT)) {
                err_code = static_cast<const WINHTTP_ASYNC_RESULT*>(lpvStatusInformation)->dwError;
            }
            ctx->async_error.store(err_code, std::memory_order_release);
            ctx->failed.store(true, std::memory_order_release);
            ctx->last_status.store(dwInternetStatus, std::memory_order_release);
            if (ctx->step_event) SetEvent(ctx->step_event);
            return;
        }
        default:
            return;
    }
}

bool async_call_ok(BOOL ret) noexcept {
    if (ret) return true;
    return GetLastError() == ERROR_IO_PENDING;
}

bool wait_for_step_or_cancel(HANDLE step_event,
                             const std::shared_ptr<HttpCancelState>& cancel,
                             bool& out_cancelled) noexcept {
    out_cancelled = false;
    if (cancel && cancel->is_cancelled()) {
        out_cancelled = true;
        return false;
    }
    HANDLE cancel_event = cancel ? static_cast<HANDLE>(cancel->native_event_handle()) : nullptr;
    if (cancel_event) {
        HANDLE handles[2] = {cancel_event, step_event};
        DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0) {
            out_cancelled = true;
            return false;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            return true;
        }
        return false;
    }
    DWORD w = WaitForSingleObject(step_event, INFINITE);
    return w == WAIT_OBJECT_0;
}

} // namespace

HttpCancelState::HttpCancelState() {
    event_handle_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

HttpCancelState::~HttpCancelState() {
    if (event_handle_) {
        CloseHandle(static_cast<HANDLE>(event_handle_));
        event_handle_ = nullptr;
    }
}

void HttpCancelState::cancel() noexcept {
    cancelled_.store(true, std::memory_order_release);
    if (event_handle_) {
        SetEvent(static_cast<HANDLE>(event_handle_));
    }
    try {
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lk(hook_mu_);
            hook = on_cancel_hook_;
        }
        if (hook) {
            hook();
        }
    } catch (...) {
        // Never throw from cancel()
    }
}

void HttpCancelState::set_on_cancel_hook(std::function<void()> hook) {
    bool already_cancelled = false;
    {
        std::lock_guard<std::mutex> lk(hook_mu_);
        on_cancel_hook_ = std::move(hook);
        already_cancelled = cancelled_.load(std::memory_order_acquire);
    }
    if (already_cancelled) {
        try {
            std::function<void()> h;
            {
                std::lock_guard<std::mutex> lk(hook_mu_);
                h = on_cancel_hook_;
            }
            if (h) h();
        } catch (...) {
        }
    }
}

int winhttp_active_handle_count() noexcept {
    return g_active_winhttp_handles.load(std::memory_order_relaxed);
}

LocalHttpResult winhttp_local_request_with_fault(const HttpRequest& request,
                                                std::shared_ptr<HttpCancelState> cancel,
                                                WinHttpInitFault fault) {
    LocalHttpResult res;
    const std::string_view url = request.url;
    const std::string_view bearer_token = request.bearer_token;
    if ((request.method != "GET" && request.method != "PATCH" && request.method != "PUT") ||
        request.body.size() > (std::numeric_limits<DWORD>::max)() ||
        bearer_token.find_first_of("\r\n") != std::string_view::npos ||
        request.if_match.find_first_of("\r\n") != std::string::npos) {
        res.error_code = "invalid_request";
        return res;
    }
    if (cancel) {
        if (!cancel->valid()) {
            res.error_code = "cancel_event_invalid";
            return res;
        }
        if (cancel->is_cancelled()) {
            res.cancelled = true;
            res.error_code = "cancelled";
            return res;
        }
    }

    std::wstring wurl = utf8_to_wide(url);
    if (wurl.empty()) {
        res.error_code = "invalid_url";
        return res;
    }

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        res.error_code = "invalid_url";
        return res;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) {
        res.error_code = "unsupported_scheme";
        return res;
    }

    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path;
    if (uc.dwUrlPathLength > 0) {
        path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        path = L"/";
    }
    if (uc.dwExtraInfoLength > 0) {
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    AsyncWinHttpGuard guard;

    if (fault == WinHttpInitFault::FailEventCreate) {
        res.error_code = "event_create_failed";
        return res;
    }
    guard.ctx->step_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    guard.ctx->closing_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!guard.ctx->step_event || !guard.ctx->closing_event) {
        res.error_code = "event_create_failed";
        return res;
    }

    // WINHTTP_ACCESS_TYPE_NO_PROXY bypasses CPA global proxy and system/env proxies.
    // WINHTTP_FLAG_ASYNC enables supported event-driven cancellation without cross-thread handle closing.
    guard.hSession = WinHttpOpen(L"xingchi-turn-fold/0.3.0",
                                 WINHTTP_ACCESS_TYPE_NO_PROXY,
                                 WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS,
                                 WINHTTP_FLAG_ASYNC);
    if (!guard.hSession) {
        res.error_code = "winhttp_open_failed";
        return res;
    }
    g_active_winhttp_handles.fetch_add(1, std::memory_order_relaxed);

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (fault == WinHttpInitFault::FailRedirectPolicy ||
        !WinHttpSetOption(guard.hSession, WINHTTP_OPTION_REDIRECT_POLICY,
                          &redirect_policy, sizeof(redirect_policy))) {
        res.error_code = "winhttp_redirect_policy_failed";
        return res;
    }

    guard.hConnect = WinHttpConnect(guard.hSession, host.c_str(), uc.nPort, 0);
    if (!guard.hConnect) {
        res.error_code = "winhttp_connect_failed";
        return res;
    }
    g_active_winhttp_handles.fetch_add(1, std::memory_order_relaxed);

    DWORD req_flags = WINHTTP_FLAG_BYPASS_PROXY_CACHE;
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) {
        req_flags |= WINHTTP_FLAG_SECURE;
    }
    const std::wstring method = utf8_to_wide(request.method);
    guard.hRequest = WinHttpOpenRequest(guard.hConnect, method.c_str(), path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
    if (!guard.hRequest) {
        res.error_code = "winhttp_open_request_failed";
        return res;
    }
    g_active_winhttp_handles.fetch_add(1, std::memory_order_relaxed);

    if (!WinHttpSetOption(guard.hRequest, WINHTTP_OPTION_REDIRECT_POLICY,
                          &redirect_policy, sizeof(redirect_policy))) {
        res.error_code = "winhttp_redirect_policy_failed";
        return res;
    }

    DWORD_PTR ctx_ptr = reinterpret_cast<DWORD_PTR>(guard.ctx.get());
    if (fault == WinHttpInitFault::FailSetContext ||
        !WinHttpSetOption(guard.hRequest, WINHTTP_OPTION_CONTEXT_VALUE, &ctx_ptr, sizeof(ctx_ptr))) {
        res.error_code = "winhttp_set_context_failed";
        return res;
    }

    WINHTTP_STATUS_CALLBACK prev_cb =
        (fault == WinHttpInitFault::FailSetCallback)
            ? WINHTTP_INVALID_STATUS_CALLBACK
            : WinHttpSetStatusCallback(
                  guard.hRequest, winhttp_status_callback,
                  WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0);
    if (prev_cb == WINHTTP_INVALID_STATUS_CALLBACK) {
        res.error_code = "winhttp_set_callback_failed";
        return res;
    }
    guard.callback_installed = true;

    // Build Authorization header in-place inside a single ScopedWStringZero-guarded buffer
    std::wstring auth_header;
    ScopedWStringZero auth_header_guard(auth_header);
    if (!bearer_token.empty()) {
        std::wstring wtok = utf8_to_wide(bearer_token);
        ScopedWStringZero wtok_guard(wtok);
        static constexpr wchar_t kPrefix[] = L"Authorization: Bearer ";
        static constexpr wchar_t kSuffix[] = L"\r\n";
        auth_header.reserve((sizeof(kPrefix) / sizeof(wchar_t) - 1) + wtok.size() +
                            (sizeof(kSuffix) / sizeof(wchar_t) - 1));
        auth_header.append(kPrefix);
        auth_header.append(wtok);
        auth_header.append(kSuffix);
    }
    if (request.method != "GET") {
        auth_header.append(L"Content-Type: application/json\r\n");
    }
    if (!request.if_match.empty()) {
        auth_header.append(L"If-Match: ");
        auth_header.append(utf8_to_wide(request.if_match));
        auth_header.append(L"\r\n");
    }

    // Step 1: SendRequest
    ResetEvent(guard.ctx->step_event);
    guard.ctx->failed.store(false, std::memory_order_release);
    if (!async_call_ok(WinHttpSendRequest(
            guard.hRequest,
            auth_header.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : auth_header.c_str(),
            auth_header.empty() ? 0 : static_cast<DWORD>(auth_header.size()),
            request.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(request.body.data()),
            static_cast<DWORD>(request.body.size()), static_cast<DWORD>(request.body.size()), ctx_ptr))) {
        res.error_code = "winhttp_send_failed";
        return res;
    }
    bool was_cancelled = false;
    if (!wait_for_step_or_cancel(guard.ctx->step_event, cancel, was_cancelled)) {
        res.cancelled = was_cancelled;
        res.error_code = was_cancelled ? "cancelled" : "wait_failed";
        return res;
    }
    if (guard.ctx->failed.load(std::memory_order_acquire)) {
        res.error_code = "winhttp_send_error";
        return res;
    }

    // Step 2: ReceiveResponse
    ResetEvent(guard.ctx->step_event);
    guard.ctx->failed.store(false, std::memory_order_release);
    if (!async_call_ok(WinHttpReceiveResponse(guard.hRequest, nullptr))) {
        res.error_code = "winhttp_receive_failed";
        return res;
    }
    if (!wait_for_step_or_cancel(guard.ctx->step_event, cancel, was_cancelled)) {
        res.cancelled = was_cancelled;
        res.error_code = was_cancelled ? "cancelled" : "wait_failed";
        return res;
    }
    if (guard.ctx->failed.load(std::memory_order_acquire)) {
        res.error_code = "winhttp_receive_error";
        return res;
    }

    // Step 3: Query status code
    DWORD status_code = 0;
    DWORD status_len = sizeof(status_code);
    if (!WinHttpQueryHeaders(guard.hRequest,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &status_code, &status_len, WINHTTP_NO_HEADER_INDEX)) {
        res.error_code = "winhttp_query_status_failed";
        return res;
    }
    res.status_code = static_cast<int>(status_code);
    const auto read_header = [&](const wchar_t* name) -> std::string {
        DWORD bytes = 0;
        if (!WinHttpQueryHeaders(guard.hRequest, WINHTTP_QUERY_CUSTOM, name,
                                 nullptr, &bytes, WINHTTP_NO_HEADER_INDEX)) {
            if (GetLastError() == ERROR_WINHTTP_HEADER_NOT_FOUND) return {};
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
        }
        std::wstring value(bytes / sizeof(wchar_t) + 1, L'\0');
        ScopedWStringZero value_guard(value);
        if (!WinHttpQueryHeaders(guard.hRequest, WINHTTP_QUERY_CUSTOM, name,
                                 value.data(), &bytes, WINHTTP_NO_HEADER_INDEX)) return {};
        const int count = static_cast<int>(bytes / sizeof(wchar_t));
        if (count == 0) return {};
        const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), count,
                                            nullptr, 0, nullptr, nullptr);
        if (size <= 0) return {};
        std::string out(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.data(), count, out.data(), size, nullptr, nullptr);
        return out;
    };
    res.etag = read_header(L"ETag");
    res.server_id = read_header(L"X-Cpa-Server-Id");

    // Step 4: Loop QueryDataAvailable -> ReadData using guard.read_chunk (owned by AsyncWinHttpGuard
    // so it always outlives hRequest & HANDLE_CLOSING) and zero-on-grow SecureByteBuffer.
    SecureByteBuffer body_buf;

    while (true) {
        if (cancel && cancel->is_cancelled()) {
            res.cancelled = true;
            res.error_code = "cancelled";
            return res;
        }
        ResetEvent(guard.ctx->step_event);
        guard.ctx->failed.store(false, std::memory_order_release);
        guard.ctx->data_available.store(0, std::memory_order_release);
        if (!async_call_ok(WinHttpQueryDataAvailable(guard.hRequest, nullptr))) {
            res.error_code = "winhttp_query_data_failed";
            return res;
        }
        if (!wait_for_step_or_cancel(guard.ctx->step_event, cancel, was_cancelled)) {
            res.cancelled = was_cancelled;
            res.error_code = was_cancelled ? "cancelled" : "wait_failed";
            return res;
        }
        if (guard.ctx->failed.load(std::memory_order_acquire)) {
            res.error_code = "winhttp_query_data_error";
            return res;
        }
        DWORD avail = guard.ctx->data_available.load(std::memory_order_acquire);
        if (avail == 0) {
            break;
        }
        if (!guard.read_chunk.empty()) {
            secure_zero(guard.read_chunk.data(), guard.read_chunk.size());
        }
        guard.read_chunk.resize(avail);
        ResetEvent(guard.ctx->step_event);
        guard.ctx->failed.store(false, std::memory_order_release);
        guard.ctx->bytes_read.store(0, std::memory_order_release);
        if (!async_call_ok(WinHttpReadData(guard.hRequest, guard.read_chunk.data(), avail, nullptr))) {
            res.error_code = "winhttp_read_failed";
            return res;
        }
        if (!wait_for_step_or_cancel(guard.ctx->step_event, cancel, was_cancelled)) {
            res.cancelled = was_cancelled;
            res.error_code = was_cancelled ? "cancelled" : "wait_failed";
            return res;
        }
        if (guard.ctx->failed.load(std::memory_order_acquire)) {
            res.error_code = "winhttp_read_error";
            return res;
        }
        DWORD nread = guard.ctx->bytes_read.load(std::memory_order_acquire);
        if (nread == 0) {
            break;
        }
        body_buf.append(guard.read_chunk.data(), nread);
        secure_zero(guard.read_chunk.data(), guard.read_chunk.size());
    }

    guard.close_all();
    res.ok = true;
    res.body = body_buf.extract_string_and_zero();
    return res;
}

LocalHttpResult winhttp_local_request(const HttpRequest& request,
                                     std::shared_ptr<HttpCancelState> cancel) {
    return winhttp_local_request_with_fault(request, std::move(cancel), WinHttpInitFault::None);
}

LocalHttpResult winhttp_local_get_with_fault(std::string_view url,
                                             std::string_view bearer_token,
                                             std::shared_ptr<HttpCancelState> cancel,
                                             WinHttpInitFault fault) {
    HttpRequest request;
    request.url.assign(url);
    request.bearer_token.assign(bearer_token);
    ScopedStringZero key_guard(request.bearer_token);
    return winhttp_local_request_with_fault(request, std::move(cancel), fault);
}

LocalHttpResult winhttp_local_get(std::string_view url,
                                  std::string_view bearer_token,
                                  std::shared_ptr<HttpCancelState> cancel) {
    return winhttp_local_get_with_fault(url, bearer_token, std::move(cancel), WinHttpInitFault::None);
}

} // namespace xctf
