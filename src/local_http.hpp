#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace xctf {

class HttpCancelState {
public:
    HttpCancelState();
    ~HttpCancelState();

    HttpCancelState(const HttpCancelState&) = delete;
    HttpCancelState& operator=(const HttpCancelState&) = delete;

    bool valid() const noexcept { return event_handle_ != nullptr; }
    void cancel() noexcept;
    bool is_cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }
    void* native_event_handle() const noexcept { return event_handle_; }

    // Optional hook for unit test mock cancellation notifications.
    void set_on_cancel_hook(std::function<void()> hook);

private:
    std::atomic<bool> cancelled_{false};
    void* event_handle_ = nullptr; // HANDLE
    std::mutex hook_mu_;
    std::function<void()> on_cancel_hook_;
};

struct LocalHttpResult {
    bool ok = false;
    bool cancelled = false;
    int status_code = 0;
    std::string body;
    std::string error_code;
    std::string etag;
    std::string server_id;
};

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::string bearer_token;
    std::string body;
    std::string if_match;
    std::string expected_server_id;
};

using LocalHttpRequestFn = std::function<LocalHttpResult(
    const HttpRequest& request,
    std::shared_ptr<HttpCancelState> cancel)>;

using LocalHttpGetFn = std::function<LocalHttpResult(
    std::string_view url,
    std::string_view bearer_token,
    std::shared_ptr<HttpCancelState> cancel)>;

enum class WinHttpInitFault {
    None,
    FailEventCreate,
    FailSetContext,
    FailSetCallback,
    FailRedirectPolicy
};

LocalHttpResult winhttp_local_request(const HttpRequest& request,
                                     std::shared_ptr<HttpCancelState> cancel);
LocalHttpResult winhttp_local_request_with_fault(const HttpRequest& request,
                                                std::shared_ptr<HttpCancelState> cancel,
                                                WinHttpInitFault fault);

LocalHttpResult winhttp_local_get(std::string_view url,
                                  std::string_view bearer_token,
                                  std::shared_ptr<HttpCancelState> cancel);

// Internal test entry points for fault-injection and handle-leak verification.
LocalHttpResult winhttp_local_get_with_fault(std::string_view url,
                                             std::string_view bearer_token,
                                             std::shared_ptr<HttpCancelState> cancel,
                                             WinHttpInitFault fault);

int winhttp_active_handle_count() noexcept;

} // namespace xctf
