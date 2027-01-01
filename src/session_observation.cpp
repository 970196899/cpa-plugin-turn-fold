#include "session_observation.hpp"
#include "management.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <cstring>
#include <list>
#include <new>
#include <utility>
#define NOMINMAX
#include <windows.h>
#include <objbase.h>

namespace xctf {
#ifdef XCTF_TESTING
thread_local ObservationTestFault observation_test_fault = ObservationTestFault::None;
extern thread_local int observation_scans;
static void observation_fault(ObservationTestFault point) {
    if (observation_test_fault == point) { observation_test_fault = ObservationTestFault::None; throw std::bad_alloc(); }
}
#define OBS_FAULT(point) observation_fault(ObservationTestFault::point)
#else
#define OBS_FAULT(point) ((void)0)
#endif
namespace {
const JsonValue* unique_field(const JsonValue& object, std::string_view name, bool& valid) {
    const JsonValue* found = nullptr;
    if (!object.is_object()) { valid = false; return nullptr; }
    for (const auto& item : object.as_object()) if (item.first == name) {
        if (found) valid = false;
        found = &item.second;
    }
    return found;
}
struct Candidate {
    std::string value, kind;
    bool invalid = false, conflict = false;
    void add(const JsonValue* v, std::string_view identity_kind) {
        if (!v) return;
        if (!v->is_string()) { invalid = true; return; }
        const auto& raw = v->as_string();
        for (unsigned char c : raw) if (c < 32 || c == 127) { invalid = true; return; }
        auto next = go_trim_space(raw);
        if (next.empty()) { invalid = true; return; }
        if (!value.empty() && (value != next || kind != identity_kind)) conflict = true;
        else { value = std::move(next); kind = identity_kind; }
    }
};
void digest_part(Sha256& hash, std::string_view value) {
    uint64_t size = value.size();
    for (int i = 0; i < 8; ++i) hash.update_byte(static_cast<uint8_t>(size >> (i * 8)));
    hash.update(value);
}
struct ObservationCounters {
    uint64_t started = 0, succeeded = 0, failed = 0, canceled = 0, rejected = 0, in_flight = 0, terminal_unknown = 0;
    uint64_t after_auth_observations = 0, reselections = 0, folded_requests = 0, latest_sequence = 0;
    int64_t observed_since_ms = 0, last_activity_ms = 0, last_error_at_ms = 0;
    ObservationMetrics metrics;
    ObservationFold fold = ObservationFold::Unknown;
    uint64_t folded_turns = 0;
    std::optional<UpstreamErrorCategory> last_error;
    bool incomplete = false;
    void start(int64_t now) noexcept {
        if (started == 0) observed_since_ms = now;
        ++started; ++in_flight; last_activity_ms = now;
    }
    void withdraw(bool folded) noexcept {
        --started; --in_flight;
        if (folded) --folded_requests;
    }
    void accept(int64_t now, bool folded) noexcept { start(now); if (folded) ++folded_requests; }
    void terminal(ObservationOutcome outcome, UpstreamErrorCategory category, int64_t now) noexcept {
        --in_flight;
        switch (outcome) {
        case ObservationOutcome::Succeeded: ++succeeded; break;
        case ObservationOutcome::Failed: ++failed; break;
        case ObservationOutcome::Rejected: ++failed; ++rejected; break;
        case ObservationOutcome::Canceled: ++canceled; break;
        default: ++terminal_unknown; incomplete = true; break;
        }
        last_activity_ms = now;
        if (outcome == ObservationOutcome::Failed || outcome == ObservationOutcome::Rejected) { last_error = category; last_error_at_ms = now; }
    }
    void latest(uint64_t sequence, const ObservationAttempt& attempt, int64_t now) noexcept {
        last_activity_ms = now;
        incomplete = incomplete || attempt.metrics.incomplete || attempt.identity.incomplete;
        if (sequence < latest_sequence) return;
        latest_sequence = sequence; metrics = attempt.metrics; fold = attempt.fold; folded_turns = attempt.folded_turns;
    }
    void invalidate(uint64_t sequence) noexcept {
        incomplete = true;
        if (latest_sequence == sequence) { metrics = {}; fold = ObservationFold::Unknown; }
    }
};
void nullable_count(JsonValue& out, const char* key, const std::optional<uint64_t>& count) {
    out.set(key, count ? JsonValue::make_uint(*count) : JsonValue::make_null());
}
JsonValue counters_json(const ObservationCounters& c) {
    auto out = JsonValue::make_object();
    out.set("observed_since_ms", JsonValue::make_int(c.observed_since_ms));
    out.set("last_activity_ms", JsonValue::make_int(c.last_activity_ms));
    out.set("started", JsonValue::make_uint(c.started)); out.set("succeeded", JsonValue::make_uint(c.succeeded));
    out.set("failed", JsonValue::make_uint(c.failed)); out.set("canceled", JsonValue::make_uint(c.canceled));
    out.set("rejected", JsonValue::make_uint(c.rejected)); out.set("in_flight", JsonValue::make_uint(c.in_flight));
    out.set("terminal_unknown", JsonValue::make_uint(c.terminal_unknown));
    out.set("after_auth_observations", JsonValue::make_uint(c.after_auth_observations));
    out.set("visible_reselection_observed", JsonValue::make_bool(c.reselections != 0));
    out.set("visible_reselection_events", JsonValue::make_uint(c.reselections));
    out.set("client_retry_count", JsonValue::make_null()); out.set("hidden_retry_count", JsonValue::make_null());
    nullable_count(out, "message_count", c.metrics.message_count); nullable_count(out, "assistant_message_count", c.metrics.assistant_message_count);
    nullable_count(out, "tool_call_count", c.metrics.tool_call_count); nullable_count(out, "tool_result_count", c.metrics.tool_result_count);
    out.set("folded_requests", JsonValue::make_uint(c.folded_requests));
    out.set("last_fold_status", JsonValue::make_string(c.fold == ObservationFold::Folded ? "folded" : c.fold == ObservationFold::NotFolded ? "not_folded" : "unknown"));
    out.set("last_folded_turns", c.fold == ObservationFold::Unknown ? JsonValue::make_null() : JsonValue::make_uint(c.folded_turns));
    out.set("last_error_category", c.last_error ? JsonValue::make_string(std::string(error_category_name(*c.last_error))) : JsonValue::make_null());
    out.set("last_error_at_ms", c.last_error ? JsonValue::make_int(c.last_error_at_ms) : JsonValue::make_null());
    out.set("observation_incomplete", JsonValue::make_bool(c.incomplete));
    return out;
}
}
struct ObservationGroup {
    ObservationRoute route;
    ObservationCounters counts;
};
struct ObservationNode {
    std::string digest;
    ObservationCounters counts, unattributed;
    std::list<ObservationGroup> groups;
};
struct SessionObservationStore::Impl {
    std::array<uint8_t,16> nonce{};
    uint64_t epoch = 0, evicted = 0;
    bool available = false, incomplete = false, uncorrelated = false;
    ObservationCounters unattributed;
    std::list<std::shared_ptr<ObservationNode>> sessions;
    ~Impl() { SecureZeroMemory(nonce.data(), nonce.size()); }
    std::shared_ptr<ObservationNode> find(std::string_view digest) const {
        for (const auto& node : sessions) if (node->digest == digest) return node;
        return {};
    }
    void touch(const std::shared_ptr<ObservationNode>& node, int64_t now) noexcept {
        node->counts.last_activity_ms = now;
        for (auto it = sessions.begin(); it != sessions.end(); ++it) if (*it == node) { sessions.splice(sessions.end(), sessions, it); return; }
    }
    std::string digest(std::string_view domain, std::initializer_list<std::string_view> parts) const {
        Sha256 hash; digest_part(hash, domain); hash.update(nonce.data(), nonce.size());
        for (const auto part : parts) digest_part(hash,part);
        return hash.final_hex();
    }
};

ObservationToken::ObservationToken(ObservationToken&& other) noexcept { *this = std::move(other); }
ObservationToken& ObservationToken::operator=(ObservationToken&& other) noexcept {
    if (this == &other) return *this;
    // 覆盖活令牌前，调用者必须先 abandon；移动不产生第二份计数所有权。
    node_ = std::move(other.node_); group_ = std::exchange(other.group_,nullptr);
    epoch_ = other.epoch_; sequence_ = other.sequence_; attempts_ = other.attempts_;
    active_ = std::exchange(other.active_,false); assigned_ = other.assigned_; conflict_ = other.conflict_;
    route_ambiguous_ = other.route_ambiguous_; fold_counted_ = other.fold_counted_;
    return *this;
}
SessionObservationStore::SessionObservationStore(int64_t now) : impl_(std::make_unique<Impl>()) { reset(now); }
SessionObservationStore::~SessionObservationStore() = default;
void SessionObservationStore::reset(int64_t) noexcept {
    auto& p=*impl_; p.available=false; ++p.epoch; p.sessions.clear(); p.unattributed={}; p.evicted=0; p.incomplete=false; p.uncorrelated=false;
    SecureZeroMemory(p.nonce.data(),p.nonce.size());
    try {
        OBS_FAULT(Guid);
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return;
        static_assert(sizeof(guid)==16,"GUID size"); std::memcpy(p.nonce.data(),&guid,p.nonce.size()); SecureZeroMemory(&guid,sizeof(guid));
        p.available=true;
    } catch (...) { p.incomplete=true; }
}
void SessionObservationStore::mark_incomplete() noexcept { impl_->incomplete=true; }
void SessionObservationStore::mark_uncorrelated() noexcept { impl_->uncorrelated=true; impl_->incomplete=true; }
ObservationIdentity SessionObservationStore::identify(const JsonValue& envelope, std::string_view raw_body, ObservationBodyVisibility visibility) const noexcept {
    if (visibility==ObservationBodyVisibility::Unavailable) return {ObservationIdentityState::PendingEvidence,{},false};
    if (visibility!=ObservationBodyVisibility::Complete) return {ObservationIdentityState::Unattributed,{},true};
    JsonValue fields;
    ScopedJsonZero guard(fields);
    scan_observation_input({}, raw_body, fields);
    return identify_fields(envelope, fields);
}
ObservationIdentity SessionObservationStore::identify_fields(const JsonValue& envelope, const JsonValue& body) const noexcept {
    try {
        OBS_FAULT(Identify);
        if (!impl_->available) return {};
        if (!body.is_object()) return {ObservationIdentityState::Unattributed,{},true};
        bool valid=true;
        Candidate session,agent,scope;
        scope.add(unique_field(envelope,"CallerScope",valid),"scope");
        const auto* metadata=unique_field(envelope,"Metadata",valid);
        if(metadata) scope.add(unique_field(*metadata,"caller_scope",valid),"scope");
        const auto* headers=unique_field(envelope,"Headers",valid);
        if(headers) {
            if(!headers->is_object()) valid=false;
            else for(const auto& field:headers->as_object()) {
                auto name=go_to_lower_utf8(field.first);
                std::string_view kind;
                if(name=="x-claude-code-session-id") kind="claude_session";
                else if(name=="session-id" || name=="session_id" || name=="x-session-id") kind="session";
                else if(name=="x-conversation-id") kind="conversation";
                else if(name=="x-thread-id") kind="thread";
                else if(name=="x-claude-code-agent-id") kind="agent";
                else continue;
                auto& candidate=kind=="agent"?agent:session;
                if(field.second.is_array()) {
                    if(field.second.as_array().empty()) candidate.invalid=true;
                    for(const auto& v:field.second.as_array()) candidate.add(&v,kind);
                } else candidate.add(&field.second,kind);
            }
        }
        const auto scan_identity=[&](const JsonValue& object) {
            session.add(unique_field(object,"session_id",valid),"session");
            session.add(unique_field(object,"conversation_id",valid),"conversation");
            session.add(unique_field(object,"thread_id",valid),"thread");
            agent.add(unique_field(object,"agent_id",valid),"agent");
            agent.add(unique_field(object,"subagent_id",valid),"agent");
        };
        scan_identity(body);
        const auto* meta=unique_field(body,"metadata",valid);
        if(meta) {
            scan_identity(*meta);
            const auto* user=unique_field(*meta,"user_id",valid);
            if(user) {
                if(!user->is_string()) valid=false;
                else {
                    const auto value=go_trim_space(user->as_string());
                    if(!value.empty() && value.front()=='{') {
                        JsonValue structured;
                        if(!json_parse(value,structured) || !structured.is_object()) valid=false;
                        else {
                            ScopedJsonZero structured_guard(structured);
                            session.add(unique_field(structured,"session_id",valid),"claude_session");
                            agent.add(unique_field(structured,"agent_id",valid),"agent");
                            agent.add(unique_field(structured,"subagent_id",valid),"agent");
                        }
                    } else {
                        const auto pos=value.rfind("_session_");
                        if(pos!=std::string::npos) {
                            const auto suffix=value.substr(pos+9);
                            if(!suffix.empty() && suffix.find_first_not_of("abcdef0123456789-")==std::string::npos) {
                                const auto v=JsonValue::make_string(suffix);session.add(&v,"claude_session");
                            }
                        }
                    }
                }
            }
        }
        if(!valid || session.conflict || agent.conflict || scope.conflict || session.invalid || agent.invalid || scope.invalid)
            return {ObservationIdentityState::Conflict,{},true};
        if(session.value.empty() || scope.value.empty()) return {};
        if(agent.value.empty()) agent.value="main";
        return {ObservationIdentityState::Resolved,impl_->digest("xctf/session-observation/v1",{scope.value,session.kind,session.value,agent.value}),false};
    } catch(...) { return {ObservationIdentityState::Unattributed,{},true}; }
}
ObservationRoute SessionObservationStore::route(std::string_view provider,std::string_view credential,std::string_view model) const noexcept {
    try {
        if(!impl_->available || provider.empty() || credential.empty() || model.empty()) return {};
        return {std::string(provider),impl_->digest("xctf/observation-credential/v1",{provider,credential}),std::string(model),true};
    } catch(...) { return {}; }
}
ObservationOutcome parse_observation_outcome(std::string_view value) noexcept {
    if(value=="succeeded")return ObservationOutcome::Succeeded;
    if(value=="failed")return ObservationOutcome::Failed;
    if(value=="canceled")return ObservationOutcome::Canceled;
    if(value=="rejected")return ObservationOutcome::Rejected;
    return ObservationOutcome::Unknown;
}

ObservationMetrics measure_observation_input(std::string_view format, std::string_view raw) noexcept {
    JsonValue fields;
    ScopedJsonZero guard(fields);
    return scan_observation_input(format, raw, fields);
}

// 仅解码身份标量及计数所需的键、角色和类型。统计结构异常不妨碍提取独立的身份信息。
ObservationMetrics scan_observation_input(std::string_view format, std::string_view raw, JsonValue& fields) noexcept {
    clear_sensitive_json(fields);
    try {
        JsonValue identity = JsonValue::make_object();
        ScopedJsonZero guard(identity);
        const bool claude=format=="claude", chat=format=="openai", responses=format=="openai-response" || format=="codex";
        enum class Context { Root, Metadata, Messages, Message, Content, Block, Tools, Tool, Input, Item, Other };
        struct Frame {
            Context context=Context::Other;
            std::string key,role,type;
            uint32_t seen=0;
            uint64_t calls=0,results=0;
            bool content=false, function=false;
        };
        std::vector<Frame> stack;
        uint64_t messages=0,assistants=0,calls=0,results=0;
        bool valid=claude||chat||responses, found=false;
        const auto identity_scalar = [](std::string_view key) {
            return key=="session_id" || key=="conversation_id" || key=="thread_id" || key=="agent_id" || key=="subagent_id";
        };
#ifdef XCTF_TESTING
        ++observation_scans;
#endif
        const bool parsed=walk_json_tokens(raw,[&](JsonTokenKind kind,std::string_view token) {
            if(kind==JsonTokenKind::Key) {
                if(stack.empty())return false;
                auto& f=stack.back(); if(f.context==Context::Other)return true;
                if(!decode_json_string_token(token,f.key))return false;
                uint32_t bit=0;
                if(f.context==Context::Root) { if(f.key=="messages")bit=1;if(f.key=="input")bit=2; }
                else { if(f.key=="role")bit=1;if(f.key=="type")bit=2;if(f.key=="content")bit=4;if(f.key=="tool_calls")bit=8;if(f.key=="function_call")bit=16; }
                if(bit && (f.seen&bit))valid=false;
                f.seen|=bit;return true;
            }
            if(kind==JsonTokenKind::ObjectEnd || kind==JsonTokenKind::ArrayEnd) {
                if(stack.empty())return false;
                Frame f=std::move(stack.back());stack.pop_back();
                if(f.context==Context::Message) {
                    const bool assistant = f.role=="assistant";
                    const bool tool_message = chat && (f.role=="tool" || f.role=="function");
                    if (!assistant && f.role!="user" && !tool_message && !(chat && (f.role=="system" || f.role=="developer"))) valid=false;
                    if (!f.content && !(chat && assistant && (f.calls || f.function))) valid=false;
                    if ((!assistant && (f.calls || f.function)) || (f.role!="user" && f.results)) valid=false;
                    ++messages;
                    if (assistant) { ++assistants; calls+=f.calls+(f.function?1:0); }
                    results+=f.results;
                    if(tool_message)++results;
                } else if(f.context==Context::Block) {
                    if(stack.size()<2)return false;
                    auto& m=stack[stack.size()-2];
                    if (chat) {
                        if (f.type!="text" && f.type!="image_url" && f.type!="input_audio" && f.type!="file" && f.type!="refusal") valid=false;
                    } else if(f.type=="tool_use")++m.calls;
                    else if(f.type=="tool_result")++m.results;
                    else if(f.type!="text"&&f.type!="image"&&f.type!="document"&&f.type!="thinking"&&f.type!="redacted_thinking"&&
                        f.type!="server_tool_use"&&f.type!="web_search_tool_result"&&f.type!="tool_reference"&&f.type!="container_upload") valid=false;
                } else if(f.context==Context::Tool) {
                    if(stack.size()<2)return false;
                    ++stack[stack.size()-2].calls;
                } else if(f.context==Context::Item) {
                    if(f.type=="message" || (f.type.empty()&&!f.role.empty())) {
                        if(!f.content || (f.role!="assistant" && f.role!="user" && f.role!="system" && f.role!="developer")) valid=false;
                        ++messages;if(f.role=="assistant")++assistants;
                    } else if(f.type=="function_call"||f.type=="custom_tool_call")++calls;
                    else if(f.type=="function_call_output"||f.type=="custom_tool_call_output")++results;
                    else if(f.type!="reasoning"&&f.type!="item_reference")valid=false;
                }
                return true;
            }
            const bool object=kind==JsonTokenKind::ObjectStart,array=kind==JsonTokenKind::ArrayStart,container=object||array;
            if(stack.empty()) { if(!object)return false;Frame f;f.context=Context::Root;stack.push_back(std::move(f));return true; }
            auto& parent=stack.back();Context next=Context::Other;
            if (parent.context==Context::Root && parent.key=="metadata") {
                identity.as_object().emplace_back("metadata",object ? JsonValue::make_object() : JsonValue::make_null());
                if(object)next=Context::Metadata;
            } else if ((parent.context==Context::Root || parent.context==Context::Metadata) &&
                       (identity_scalar(parent.key) || (parent.context==Context::Metadata && parent.key=="user_id"))) {
                auto& into = parent.context==Context::Root ? identity : identity.as_object().back().second;
                JsonValue value;
                if(kind==JsonTokenKind::String) {
                    std::string scalar;
                    if(!decode_json_string_token(token,scalar))return false;
                    value=JsonValue::make_string(std::move(scalar));
                }
                // 保留重复键以供冲突判定，不能由 set 静默覆盖。
                into.as_object().emplace_back(parent.key,std::move(value));
            } else if(parent.context==Context::Root && ((!responses&&parent.key=="messages")||(responses&&parent.key=="input"))) {
                found=true;
                if(array)next=responses?Context::Input:Context::Messages;
                else if(responses&&kind==JsonTokenKind::String)messages=1;
                else valid=false;
            } else if(parent.context==Context::Messages) { if(!object)valid=false;else next=Context::Message; }
            else if(parent.context==Context::Input) { if(!object)valid=false;else next=Context::Item; }
            else if(parent.context==Context::Content) { if(!object)valid=false;else next=Context::Block; }
            else if(parent.context==Context::Tools) { if(!object)valid=false;else next=Context::Tool; }
            else if(parent.context==Context::Message) {
                if(parent.key=="content") {
                    parent.content=array || kind==JsonTokenKind::String;
                    if(array)next=Context::Content;
                    else if(!parent.content && !(chat&&kind==JsonTokenKind::Scalar&&token=="null"))valid=false;
                } else if(chat&&parent.key=="tool_calls") { if(!array)valid=false;else next=Context::Tools; }
                else if(chat&&parent.key=="function_call") { if(!object)valid=false;else parent.function=true; }
            } else if(parent.context==Context::Item && parent.key=="content") {
                parent.content=array || kind==JsonTokenKind::String;
            }
            if((parent.context==Context::Message||parent.context==Context::Item||parent.context==Context::Block) &&
                (parent.key=="role"||parent.key=="type")) {
                if(kind!=JsonTokenKind::String)valid=false;
                else if(!decode_json_string_token(token,parent.key=="role"?parent.role:parent.type))return false;
            }
            if(container) { Frame f;f.context=next;stack.push_back(std::move(f)); }
            return true;
        });
        if(!parsed||!stack.empty())return {};
        fields=std::move(identity);
        OBS_FAULT(Metrics);
        if(!valid||!found)return {};
        return {messages,assistants,calls,results,false};
    } catch(...) {return {};}
}

ObservationToken SessionObservationStore::begin(const ObservationStart& start) {
    ObservationToken token;
    if(!impl_->available)return token;
    if(!start.sequence){mark_uncorrelated();return token;}
    OBS_FAULT(Prepare);
    std::shared_ptr<ObservationNode> node;
    std::list<std::shared_ptr<ObservationNode>> prepared;
    if(start.identity.state==ObservationIdentityState::Resolved && !start.identity.digest.empty()) {
        node=impl_->find(start.identity.digest);
        if(!node){node=std::make_shared<ObservationNode>();node->digest=start.identity.digest;prepared.push_back(node);}
    }
    OBS_FAULT(Commit);
    if(!prepared.empty()){impl_->sessions.splice(impl_->sessions.end(),prepared);if(impl_->sessions.size()>50){impl_->sessions.pop_front();++impl_->evicted;}}
    token.epoch_=impl_->epoch;token.sequence_=start.sequence;token.active_=true;token.conflict_=start.identity.state==ObservationIdentityState::Conflict;
    if(node){token.node_=node;token.assigned_=true;node->counts.start(start.now_ms);node->unattributed.start(start.now_ms);impl_->touch(node,start.now_ms);}
    else impl_->unattributed.start(start.now_ms);
    impl_->incomplete=impl_->incomplete||start.identity.incomplete;
    return token;
}
void SessionObservationStore::observe_attempt(ObservationToken& token,const ObservationAttempt& attempt,int64_t now) {
    if(!token.active_||token.epoch_!=impl_->epoch)return;
    auto node=token.node_.lock();
    if(token.assigned_&&!node){token.active_=false;return;}
    const bool conflict=attempt.identity.state==ObservationIdentityState::Conflict ||
        (node&&attempt.identity.state==ObservationIdentityState::Resolved&&node->digest!=attempt.identity.digest);
    if(conflict) {
        if(node){
            auto& c=token.group_?token.group_->counts:node->unattributed;
            c.withdraw(token.fold_counted_);c.invalidate(token.sequence_);node->counts.withdraw(token.fold_counted_);node->counts.invalidate(token.sequence_);
            impl_->unattributed.accept(now,token.fold_counted_);
        }
        token.conflict_=true;token.assigned_=false;token.node_.reset();token.group_=nullptr;node.reset();impl_->incomplete=true;
    }
    OBS_FAULT(Prepare);
    std::list<std::shared_ptr<ObservationNode>> prepared_node;
    if(!node&&!token.conflict_&&attempt.identity.state==ObservationIdentityState::Resolved&&!attempt.identity.digest.empty()) {
        node=impl_->find(attempt.identity.digest);
        if(!node){node=std::make_shared<ObservationNode>();node->digest=attempt.identity.digest;prepared_node.push_back(node);}
    }
    ObservationGroup* selected=nullptr;
    std::list<ObservationGroup> prepared_group;
    if(node&&attempt.route.resolved) {
        for(auto& group:node->groups)if(group.route.public_provider_key==attempt.route.public_provider_key &&
            group.route.credential_digest==attempt.route.credential_digest && group.route.execution_model==attempt.route.execution_model){selected=&group;break;}
        if(!selected){prepared_group.push_back({attempt.route,{}});selected=&prepared_group.back();}
    }
    OBS_FAULT(Commit);
    if(!prepared_node.empty()) {impl_->sessions.splice(impl_->sessions.end(),prepared_node);if(impl_->sessions.size()>50){impl_->sessions.pop_front();++impl_->evicted;}}
    if(node&&!prepared_group.empty())node->groups.splice(node->groups.end(),prepared_group);
    if(node&&!token.assigned_){
        impl_->unattributed.withdraw(token.fold_counted_);node->counts.accept(now,token.fold_counted_);node->unattributed.accept(now,token.fold_counted_);
        token.assigned_=true;token.node_=node;
    }
    if(node) {
        auto* prior=token.group_;
        if(!token.route_ambiguous_){
            if(token.attempts_==0){
                if(selected){node->unattributed.withdraw(token.fold_counted_);selected->counts.accept(now,token.fold_counted_);token.group_=selected;}
            } else if(prior!=selected) {
                if(prior){prior->counts.withdraw(token.fold_counted_);node->unattributed.accept(now,token.fold_counted_);}
                token.group_=nullptr;token.route_ambiguous_=true;
            }
        }
        if(selected){++selected->counts.after_auth_observations;if(token.attempts_)++selected->counts.reselections;selected->counts.latest(token.sequence_,attempt,now);}
        else {++node->unattributed.after_auth_observations;if(token.attempts_)++node->unattributed.reselections;}
        ++node->counts.after_auth_observations;if(token.attempts_)++node->counts.reselections;
        node->counts.latest(token.sequence_,attempt,now);
        auto& bucket=token.group_?token.group_->counts:node->unattributed;
        bucket.latest(token.sequence_,attempt,now);
        if(attempt.fold==ObservationFold::Folded&&!token.fold_counted_){++node->counts.folded_requests;++bucket.folded_requests;token.fold_counted_=true;}
        impl_->touch(node,now);
    } else {
        auto& c=impl_->unattributed;++c.after_auth_observations;if(token.attempts_)++c.reselections;c.latest(token.sequence_,attempt,now);
        if(attempt.fold==ObservationFold::Folded&&!token.fold_counted_){++c.folded_requests;token.fold_counted_=true;}
    }
    ++token.attempts_;
    impl_->incomplete=impl_->incomplete||attempt.identity.incomplete||attempt.metrics.incomplete;
}
void SessionObservationStore::touch(ObservationToken& token,int64_t now) noexcept {
    if(!token.active_||token.epoch_!=impl_->epoch)return;
    if(auto node=token.node_.lock()) {
        impl_->touch(node,now);
        (token.group_ ? token.group_->counts : node->unattributed).last_activity_ms=now;
    } else if(token.assigned_)token.active_=false;
    else impl_->unattributed.last_activity_ms=now;
}
void SessionObservationStore::finish(ObservationToken& token,ObservationOutcome outcome,UpstreamErrorCategory category,int64_t now) noexcept {
    if(!token.active_||token.epoch_!=impl_->epoch)return;
    token.active_=false;
    if(auto node=token.node_.lock()) {
        node->counts.terminal(outcome,category,now);auto& bucket=token.group_?token.group_->counts:node->unattributed;bucket.terminal(outcome,category,now);impl_->touch(node,now);
    } else if(!token.assigned_)impl_->unattributed.terminal(outcome,category,now);
}
void SessionObservationStore::abandon(ObservationToken& token,ObservationLoss) noexcept {
    if(!token.active_||token.epoch_!=impl_->epoch)return;
    token.active_=false;
    const auto drop=[](ObservationCounters& c){--c.in_flight;++c.terminal_unknown;c.incomplete=true;};
    if(auto node=token.node_.lock()){drop(node->counts);drop(token.group_?token.group_->counts:node->unattributed);}
    else if(!token.assigned_)drop(impl_->unattributed);
    else return;
    impl_->incomplete=true;
}
JsonValue SessionObservationStore::snapshot() const {
    OBS_FAULT(Snapshot);
    const auto& p=*impl_;auto out=JsonValue::make_object();
    out.set("available",JsonValue::make_bool(p.available));out.set("coverage",JsonValue::make_string("observed_window_only"));
    out.set("whole_session_coverage",JsonValue::make_string("unknown"));out.set("outcome_basis",JsonValue::make_string("observed_host_terminal_events;in_flight_waits_for_terminal;route_counts_exclude_global_unattributed"));
    out.set("model_scope",JsonValue::make_string("after_auth_before_executor_override"));out.set("retry_coverage",JsonValue::make_string("partial"));
    out.set("unattributed",counters_json(p.unattributed));out.set("uncorrelated_requests_present",JsonValue::make_bool(p.uncorrelated));
    out.set("evicted_sessions",JsonValue::make_uint(p.evicted));out.set("observation_incomplete",JsonValue::make_bool(p.incomplete));
    auto sessions=JsonValue::make_array();
    for(const auto& node:p.sessions){
        auto row=counters_json(node->counts);row.set("session_digest",JsonValue::make_string(node->digest));
        row.set("route_unattributed",counters_json(node->unattributed));auto groups=JsonValue::make_array();
        for(const auto& group:node->groups){auto g=counters_json(group.counts);g.set("public_provider_key",JsonValue::make_string(group.route.public_provider_key));
            g.set("credential_digest",JsonValue::make_string(group.route.credential_digest));g.set("execution_model",JsonValue::make_string(group.route.execution_model));groups.as_array().push_back(std::move(g));}
        row.set("groups",std::move(groups));sessions.as_array().push_back(std::move(row));
    }
    out.set("sessions",std::move(sessions));return out;
}
#undef OBS_FAULT
} // namespace xctf
