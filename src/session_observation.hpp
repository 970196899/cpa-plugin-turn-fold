#pragma once

#include "json.hpp"
#include "state_store.hpp"
#include <array>
#include <memory>
#include <optional>

namespace xctf {

enum class ObservationBodyVisibility { Unavailable, Complete, Invalid };
enum class ObservationIdentityState { PendingEvidence, Resolved, Conflict, Unattributed };
enum class ObservationOutcome { Unknown, Succeeded, Failed, Canceled, Rejected };
enum class ObservationLoss { ContextDropped, ObservationFault };
enum class ObservationFold { Unknown, NotFolded, Folded };
struct ObservationIdentity {
    ObservationIdentityState state = ObservationIdentityState::Unattributed;
    std::string digest;
    bool incomplete = false;
};
struct ObservationRoute {
    std::string public_provider_key, credential_digest, execution_model;
    bool resolved = false;
};
struct ObservationMetrics {
    std::optional<uint64_t> message_count, assistant_message_count, tool_call_count, tool_result_count;
    bool incomplete = true;
};
struct ObservationStart {
    uint64_t sequence = 0;
    int64_t now_ms = 0;
    ObservationIdentity identity;
};
struct ObservationAttempt {
    ObservationIdentity identity;
    ObservationRoute route;
    ObservationMetrics metrics;
    ObservationFold fold = ObservationFold::Unknown;
    uint64_t folded_turns = 0;
};
struct ObservationNode;
struct ObservationGroup;
struct ObservationToken {
    ObservationToken() = default;
    ObservationToken(ObservationToken&& other) noexcept;
    ObservationToken& operator=(ObservationToken&& other) noexcept;
    ObservationToken(const ObservationToken&) = delete;
    ObservationToken& operator=(const ObservationToken&) = delete;
private:
    friend class SessionObservationStore;
    std::weak_ptr<ObservationNode> node_;
    ObservationGroup* group_ = nullptr;
    uint64_t epoch_ = 0, sequence_ = 0, attempts_ = 0;
    bool active_ = false, assigned_ = false, conflict_ = false, route_ambiguous_ = false, fold_counted_ = false;
};
// 单次走读，临时提取身份字段；调用者负责在当前回调结束前清零字段，不得保存。
ObservationMetrics scan_observation_input(std::string_view source_format, std::string_view raw_body,
                                          JsonValue& identity_fields) noexcept;
ObservationMetrics measure_observation_input(std::string_view source_format, std::string_view raw_body) noexcept;
ObservationOutcome parse_observation_outcome(std::string_view value) noexcept;

// 调用方持锁；只保留摘要与聚合，不调用宿主、不启动线程、不读写磁盘。
class SessionObservationStore {
public:
    explicit SessionObservationStore(int64_t now_ms);
    ~SessionObservationStore();
    SessionObservationStore(const SessionObservationStore&) = delete;
    SessionObservationStore& operator=(const SessionObservationStore&) = delete;
    ObservationIdentity identify(const JsonValue& envelope, std::string_view raw_body,
                                 ObservationBodyVisibility body_visibility) const noexcept;
    ObservationIdentity identify_fields(const JsonValue& envelope, const JsonValue& identity_fields) const noexcept;
    ObservationRoute route(std::string_view public_provider, std::string_view credential_identity,
                           std::string_view execution_model) const noexcept;
    ObservationToken begin(const ObservationStart& start);
    void observe_attempt(ObservationToken& token, const ObservationAttempt& attempt, int64_t now_ms);
    void touch(ObservationToken& token, int64_t now_ms) noexcept;
    void finish(ObservationToken& token, ObservationOutcome outcome, UpstreamErrorCategory category, int64_t now_ms) noexcept;
    void abandon(ObservationToken& token, ObservationLoss loss) noexcept;
    void reset(int64_t now_ms) noexcept;
    JsonValue snapshot() const;
    void mark_incomplete() noexcept;
    void mark_uncorrelated() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#ifdef XCTF_TESTING
enum class ObservationTestFault { None, Guid, Identify, Metrics, Prepare, Commit, Snapshot };
extern thread_local ObservationTestFault observation_test_fault;
#endif

} // namespace xctf
