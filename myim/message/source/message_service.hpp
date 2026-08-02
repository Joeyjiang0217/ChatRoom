#pragma once
// The message storage service.
//
// Two entry points that share nothing:
//   - four read RPCs, called by the gateway and by the friend service;
//   - onMessage(), the RabbitMQ consumer callback.
//
// The asymmetry between them drives most of the error handling below. A read
// RPC has a caller waiting, so a failure can be returned. The consumer has NO
// caller: nothing is waiting, nothing can be told. Its only channel back to the
// world is the acknowledgement, which is why the write path answers with a
// ConsumeResult rather than logging and moving on.
#include <atomic>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <brpc/channel.h>
#include <brpc/server.h>
#include <google/protobuf/repeated_field.h>

#include "base.pb.h"
#include "message.pb.h"
#include "user.pb.h"

#include "breaker.hpp"
#include "channel.hpp"
#include "consume_result.hpp"
#include "es.hpp"
#include "logger.hpp"
#include "message_index.hpp"
#include "message_policy.hpp"
#include "message_table.hpp"

namespace chat_im {

class MessageServiceImpl : public MsgStorageService {
public:
    // The two breaker parameters are constructor arguments rather than
    // constants so a test can use a cooldown it can afford to wait out.
    MessageServiceImpl(const MessageTable::ptr &messages,
                       const ChatSessionMemberTable::ptr &members,
                       const IndexBacklogTable::ptr &backlog,
                       const std::shared_ptr<elasticlient::Client> &es,
                       const std::string &es_index,
                       const ServiceManager::ptr &channels,
                       const std::string &user_service_name,
                       int breaker_threshold = 3,
                       long long breaker_cooldown_ms = 5000)
        : _messages(messages), _members(members), _backlog(backlog),
          _es(es), _es_index(es_index), _channels(channels),
          _user_service(user_service_name),
          _user_breaker("user-service", breaker_threshold, breaker_cooldown_ms) {}

    // Told by the server whether the index mapping was verified at startup.
    //
    // Defaults to true so that anything constructing this service directly
    // behaves as before; the server sets it to false when Elasticsearch could
    // not be reached, and the write path then routes text messages straight to
    // the backlog instead of writing into an index that does not exist yet. See
    // indexReady() for why writing anyway would be the worse option.
    void setIndexReady(bool ready) { _index_ready.store(ready); }

    // Exposed for tests and for a future /status endpoint.
    Breaker &userBreaker() { return _user_breaker; }

    // ========================================================================
    //  Write path: the queue consumer
    // ========================================================================

    ConsumeResult onMessage(const char *body, std::size_t sz) {
        // --- 1. parse ---------------------------------------------------
        // Unparseable bytes are poison: the defect is in the message, so every
        // redelivery reproduces it. Requeueing would spin the single-threaded
        // consumer and block every message behind it.
        MessageEnvelope env;
        if (env.ParseFromArray(body, static_cast<int>(sz)) == false) {
            LOG_ERROR("malformed queue payload ({} bytes), routing to DLQ", sz);
            return ConsumeResult::Reject;
        }
        const std::string rid = env.request_id();

        // --- 2. validate --------------------------------------------------
        // Parsing is not validity: proto3 has no `required`, so a nearly empty
        // payload deserializes fine and would become a row nobody can ever see.
        std::string why;
        if (validateEnvelope(env, &why) != ConsumeResult::Ok) {
            LOG_ERROR("{} invalid message, routing to DLQ: {}", rid, why);
            return ConsumeResult::Reject;
        }
        const MessageInfo &m = env.message();
        const std::string mid = m.message_id();

        // --- 3. build the row ---------------------------------------------
        MessageType type = MessageType::TEXT;
        deriveMessageType(m.content(), &type);  // validated above
        Message row(mid, m.chat_session_id(), m.sender().user_id(),
                    static_cast<unsigned char>(type), m.timestamp());
        switch (type) {
            case MessageType::TEXT:
                row.content(m.content().text().content());
                break;
            case MessageType::IMAGE:
                row.file_id(m.content().image().file_id());
                break;
            case MessageType::FILE:
                row.file_id(m.content().file().file_id());
                // Client-supplied and of any length; the column is VARCHAR(128).
                // Cutting on a byte boundary would split a UTF-8 sequence, which
                // MySQL rejects outright -- the row would fail rather than the
                // name being shortened.
                row.file_name(truncateUtf8(m.content().file().file_name(), 128));
                row.file_size(m.content().file().file_size());
                break;
            case MessageType::SPEECH:
                row.file_id(m.content().speech().file_id());
                break;
            default:
                return ConsumeResult::Reject;
        }

        // --- 4. MySQL first: the source of truth ---------------------------
        //
        // Ordering is the whole design. Writing the derived index first means an
        // Elasticsearch failure aborts before the message is persisted anywhere,
        // and the message is simply gone. Writing the truth first downgrades the
        // same failure to "temporarily not searchable", which is repairable --
        // because Elasticsearch holds nothing MySQL does not.
        //
        // Without a transaction spanning the stores, ORDER IS THE ONLY TOOL:
        // write what cannot be rebuilt, then what can.
        const DbResult db = _messages->insertWithRetry(row);
        switch (db) {
            case DbResult::Ok:
                _consecutive_systemic = 0;
                break;
            case DbResult::Retry:
                // Local retries are exhausted; escalate to the queue, which can
                // wait far longer than an event-loop thread may block.
                LOG_ERROR("{} db unavailable, returning to queue", mid);
                return ConsumeResult::Retry;
            case DbResult::Systemic:
                // Not about this row: the schema or configuration is wrong, so
                // every message fails identically. Retrying spins forever;
                // dead-lettering quietly pours production data into the DLQ.
                // The only correct response is to stop and be noticed.
                if (++_consecutive_systemic >= kSystemicAbortThreshold) {
                    LOG_FATAL("{} consecutive systemic db failures -- schema or "
                              "configuration is wrong, refusing to continue",
                              _consecutive_systemic.load());
                    abort();
                }
                return ConsumeResult::Retry;
            default:
                LOG_ERROR("{} permanently unstorable, routing to DLQ", mid);
                return ConsumeResult::Reject;
        }

        // --- 5. Elasticsearch second: derived, repairable ------------------
        // Only text is indexed; there is nothing to full-text search in an
        // attachment reference.
        if (type == MessageType::TEXT) {
            std::string why;
            if (indexMessage(m, &why) == false) {
                // Deliberately NOT a Retry. The message is already safe, and
                // requeueing would re-run the insert; worse, if Elasticsearch is
                // actually down rather than flaky, every message would bounce
                // forever and a search outage would become a total loss of
                // persistence -- the derived store dictating the truth store's
                // availability.
                //
                // Acking with only a log line is not enough either: nobody greps
                // for one line. The backlog turns it into a countable work item
                // a repair job can drain and monitoring can alert on.
                _backlog->record(mid, why);
                LOG_ERROR("{} stored but not indexed ({}); recorded in backlog", mid, why);
            }
        }
        return ConsumeResult::Ok;
    }

    // ========================================================================
    //  Read path
    // ========================================================================

    void GetRecentMsg(::google::protobuf::RpcController *,
                      const ::chat_im::GetRecentMsgReq *request,
                      ::chat_im::GetRecentMsgRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);

        if (authorize(rid, request->chat_session_id(), request->user_id(),
                      [&](const std::string &e) { fail(response, e); }) == false)
            return;

        const int count = clampPageSize(request->count());
        auto page = _messages->recent(request->chat_session_id(), count,
                                      request->has_cursor() ? &request->cursor() : nullptr);
        if (page.ok == false) return fail(response, "failed to read messages");

        finishPage(rid, page, response);
    }

    void GetHistoryMsg(::google::protobuf::RpcController *,
                       const ::chat_im::GetHistoryMsgReq *request,
                       ::chat_im::GetHistoryMsgRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);

        if (authorize(rid, request->chat_session_id(), request->user_id(),
                      [&](const std::string &e) { fail(response, e); }) == false)
            return;

        const int count = clampPageSize(request->count());
        auto page = _messages->range(request->chat_session_id(),
                                     request->start_time(), request->over_time(), count,
                                     request->has_cursor() ? &request->cursor() : nullptr);
        if (page.ok == false) return fail(response, "failed to read messages");

        finishPage(rid, page, response);
    }

    void MsgSearch(::google::protobuf::RpcController *,
                   const ::chat_im::MsgSearchReq *request,
                   ::chat_im::MsgSearchRsp *response,
                   ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);

        if (authorize(rid, request->chat_session_id(), request->user_id(),
                      [&](const std::string &e) { fail(response, e); }) == false)
            return;

        const int count = clampPageSize(request->count());

        // Elasticsearch answers only "which messages matched"; the content comes
        // from MySQL.
        //
        // Reading bodies straight out of the index makes the index a second
        // source of truth, and the two can disagree: a message indexed but never
        // persisted shows up in search and then cannot be found in the history.
        // Going back to MySQL makes that impossible -- an orphan index entry
        // resolves to nothing and drops out by itself.
        auto hits = ESSearch(_es, _es_index, count)
                        .appendMustTerm("chat_session_id", request->chat_session_id())
                        .appendMustMatch("content", request->search_key())
                        .sortByTimeDesc()
                        .search();
        if (hits.ok == false) return fail(response, "search backend unavailable");

        std::vector<std::string> ids;
        ids.reserve(hits.hits.size());
        for (const auto &h : hits.hits) {
            const std::string mid = h["_source"]["message_id"].asString();
            if (mid.empty() == false) ids.push_back(mid);
        }

        std::unordered_map<std::string, Message> rows;
        if (_messages->byIds(ids, &rows) == false)
            return fail(response, "failed to read messages");

        // Preserve the relevance/time ordering Elasticsearch returned; the map
        // lookup is only there to attach bodies.
        std::vector<Message> ordered;
        ordered.reserve(ids.size());
        for (const auto &id : ids) {
            auto it = rows.find(id);
            if (it == rows.end()) {
                // Index entry with no row behind it: exactly the inconsistency
                // described above, now visible instead of served.
                LOG_WARN("{} index hit {} has no row; skipping", rid, id);
                continue;
            }
            ordered.push_back(it->second);
        }

        bool partial = false;
        assemble(rid, ordered, response->mutable_msg_list(), &partial);
        response->set_has_more(hits.has_more);
        response->set_partial(partial);
        response->set_success(true);
    }

    void GetSessionsLastMsg(::google::protobuf::RpcController *,
                            const ::chat_im::GetSessionsLastMsgReq *request,
                            ::chat_im::GetSessionsLastMsgRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);

        // Authorize per session and silently drop the ones the caller may not
        // see, rather than failing the whole call: a conversation list is
        // assembled from the caller's own sessions, so an unauthorized entry is
        // a caller bug, not a reason to blank the screen.
        std::vector<std::string> allowed;
        for (const auto &ssid : request->chat_session_id_list()) {
            if (_members->isMember(ssid, request->user_id())) allowed.push_back(ssid);
            else LOG_WARN("{} user {} is not a member of {}; omitted",
                          rid, request->user_id(), ssid);
        }

        std::unordered_map<std::string, Message> last;
        if (_messages->lastPerSession(allowed, &last) == false)
            return fail(response, "failed to read messages");

        std::vector<Message> rows;
        std::vector<std::string> keys;
        rows.reserve(last.size());
        for (auto &kv : last) { keys.push_back(kv.first); rows.push_back(kv.second); }

        ::google::protobuf::RepeatedPtrField<MessageInfo> assembled;
        bool partial = false;
        assemble(rid, rows, &assembled, &partial);
        for (int i = 0; i < assembled.size(); ++i)
            (*response->mutable_last_msg())[keys[i]] = assembled.Get(i);

        response->set_partial(partial);
        response->set_success(true);
    }

private:
    // ------------------------------------------------------------- helpers

    template <typename Rsp>
    static void fail(Rsp *response, const std::string &errmsg) {
        response->set_success(false);
        response->set_errmsg(errmsg);
    }

    // Authorization, not authentication.
    //
    // The gateway has already established WHO the caller is and put the result
    // in user_id. It cannot establish whether they may read this conversation,
    // because it does not know who belongs to which session -- only this service
    // does. Skipping the check is what lets any logged-in user who learns a
    // chat_session_id read the whole conversation.
    template <typename FailFn>
    bool authorize(const std::string &rid, const std::string &ssid,
                   const std::string &uid, FailFn &&on_fail) {
        if (uid.empty()) {
            LOG_ERROR("{} request carries no user_id", rid);
            on_fail("request is not authenticated");
            return false;
        }
        if (_members->isMember(ssid, uid) == false) {
            LOG_WARN("{} user {} denied access to session {}", rid, uid, ssid);
            // Deliberately vague: distinguishing "no such session" from "not a
            // member" would let a caller enumerate which session ids exist.
            on_fail("not authorized for this chat session");
            return false;
        }
        return true;
    }

    template <typename Rsp>
    void finishPage(const std::string &rid, const MessagePage &page, Rsp *response) {
        bool partial = false;
        assemble(rid, page.rows, response->mutable_msg_list(), &partial);
        response->set_has_more(page.has_more);
        response->set_partial(partial);
        if (page.has_more && page.rows.empty() == false) {
            // Rows are oldest-first, so the oldest one is where the next (older)
            // page continues from. Both fields are needed: one-second timestamp
            // resolution means time alone is not a total order.
            response->mutable_next_cursor()->set_create_time(page.rows.front().create_time());
            response->mutable_next_cursor()->set_message_id(page.rows.front().message_id());
        }
        response->set_success(true);
    }

    // Turns rows into wire messages, enriching senders from the user service.
    //
    // The enrichment is deliberately batched: collect the distinct sender ids
    // across the whole page, fetch them in ONE call, then fill them in from a
    // map. Doing it per message would be an RPC per row -- and the deduplication
    // matters more than it looks, because a one-to-one chat has exactly two
    // distinct senders no matter how many messages the page holds.
    void assemble(const std::string &rid, const std::vector<Message> &rows,
                  ::google::protobuf::RepeatedPtrField<MessageInfo> *out,
                  bool *partial) {
        std::unordered_set<std::string> uids;
        for (const auto &r : rows) uids.insert(r.user_id());

        std::unordered_map<std::string, UserInfo> users;
        if (fetchUsers(rid, uids, &users) == false) {
            // Degrade rather than fail. The messages are this service's own
            // data and are perfectly good; only the display names are missing,
            // and a client can cache or re-fetch those. What matters is saying
            // so -- an unannounced blank sender is worse than an error, because
            // the caller cannot tell anything is wrong.
            LOG_WARN("{} user service unavailable; returning senders as ids only", rid);
            *partial = true;
        }

        for (const auto &r : rows) {
            MessageInfo *mi = out->Add();
            mi->set_message_id(r.message_id());
            mi->set_chat_session_id(r.session_id());
            mi->set_timestamp(r.create_time());

            // find(), never operator[]: a missing key would default-construct a
            // blank profile and ship a message with no sender at all, with
            // success=true and nothing logged.
            auto it = users.find(r.user_id());
            if (it != users.end()) {
                mi->mutable_sender()->CopyFrom(it->second);
            } else {
                mi->mutable_sender()->set_user_id(r.user_id());
                *partial = true;  // this particular sender is missing
            }

            MessageContent *c = mi->mutable_content();
            switch (static_cast<MessageType>(r.message_type())) {
                case MessageType::TEXT:
                    if (r.has_content()) c->mutable_text()->set_content(r.content());
                    break;
                case MessageType::IMAGE:
                    if (r.has_file_id()) c->mutable_image()->set_file_id(r.file_id());
                    break;
                case MessageType::FILE: {
                    auto *f = c->mutable_file();
                    if (r.has_file_id())   f->set_file_id(r.file_id());
                    if (r.has_file_name()) f->set_file_name(r.file_name());
                    if (r.has_file_size()) f->set_file_size(r.file_size());
                    break;
                }
                case MessageType::SPEECH:
                    if (r.has_file_id()) c->mutable_speech()->set_file_id(r.file_id());
                    break;
                default:
                    LOG_ERROR("{} row {} has unknown message_type {}", rid,
                              r.message_id(), static_cast<int>(r.message_type()));
                    break;
            }
            // Note what is NOT here: no attachment bytes. The response carries
            // ids, and the client fetches what it actually displays. A history
            // page with ten images would otherwise be tens of megabytes, held
            // twice in memory, once per concurrent request.
        }
    }

    // One batch call for every distinct sender on the page. Returns false when
    // the upstream could not be reached at all -- the caller degrades.
    bool fetchUsers(const std::string &rid,
                    const std::unordered_set<std::string> &uids,
                    std::unordered_map<std::string, UserInfo> *out) {
        if (uids.empty()) return true;

        auto channel = _channels->choose(_user_service);
        if (!channel) {
            // Returned BEFORE consulting the breaker, and deliberately so. A
            // half-open breaker hands out exactly one probe and waits for its
            // result; taking that probe and then bailing out here without ever
            // calling anything would leave it waiting forever, and the breaker
            // would never close again. Nothing is lost by ordering it this way:
            // discovery has already dropped the instance, so this path is
            // instant on its own -- which is precisely the outcome the breaker
            // exists to produce.
            LOG_ERROR("{} no available instance of {}", rid, _user_service);
            return false;
        }

        // Ask the breaker only once a call is actually about to be made. When
        // the upstream is known to be dead this is the difference between
        // degrading in nanoseconds and holding an RPC worker for a full
        // connect-plus-timeout budget -- per request, on a path whose own data
        // is perfectly healthy.
        if (_user_breaker.allow() == false) {
            LOG_WARN("{} breaker is open for {}; degrading without calling",
                     rid, _user_service);
            return false;
        }

        UserService_Stub stub(channel.get());
        GetMultiUserInfoReq req;
        GetMultiUserInfoRsp rsp;
        req.set_request_id(rid);
        for (const auto &id : uids) req.add_user_id_list(id);

        brpc::Controller cntl;
        stub.GetMultiUserInfo(&cntl, &req, &rsp, nullptr);
        // Both levels always: cntl.Failed() is the transport ("did the call get
        // through"), success() is the business answer ("could it be done").
        if (cntl.Failed()) {
            // An availability failure: timeout, connection refused, no route.
            // This is what the breaker counts, because it is the kind of
            // failure that repeats for every caller and costs a timeout each
            // time.
            _user_breaker.onFailure();
            LOG_ERROR("{} user service call failed: {}", rid, cntl.ErrorText());
            return false;
        }
        if (rsp.success() == false) {
            // Reachable and answering, just refusing. Counted as a SUCCESS by
            // the breaker on purpose: the round trip worked, so there is no
            // pile-up to prevent, and tripping on business errors would let a
            // caller-side bug -- a malformed request rejected every time --
            // disable a healthy dependency for everyone.
            _user_breaker.onSuccess();
            LOG_ERROR("{} user service returned an error: {}", rid, rsp.errmsg());
            return false;
        }
        _user_breaker.onSuccess();
        for (const auto &kv : rsp.users_info()) out->emplace(kv.first, kv.second);
        return true;
    }

    // Is the index known to exist with the mapping this service expects?
    //
    // When Elasticsearch was unreachable at startup the answer is no, and
    // indexing is skipped entirely rather than attempted. That looks
    // pessimistic -- the cluster may well be back -- but writing a document to
    // a missing index does not fail: ES CREATES the index, guessing every
    // field's type. The guess maps ids as analyzed text, and a mapping cannot be
    // changed afterwards without reindexing. So the choice is not "index or
    // don't"; it is "wait, or permanently corrupt the mapping".
    //
    // The wait is not indefinite. Every kIndexRecheckMs the next message pays
    // one creation attempt, and the moment it succeeds indexing resumes on its
    // own -- no restart, no operator. Everything written meanwhile is in MySQL
    // and listed in the backlog, which is what makes it recoverable.
    bool indexReady() {
        if (_index_ready.load()) return true;

        const long long now = steadyNowMs();
        long long last = _last_index_check_ms.load();
        if (now - last < kIndexRecheckMs) return false;
        // Compare-exchange so that only one thread pays for the attempt; the
        // consumer is single-threaded today, but this is also reachable from a
        // future repair job.
        if (_last_index_check_ms.compare_exchange_strong(last, now) == false) return false;

        if (ensureMessageIndex(_es, _es_index)) {
            LOG_INFO("index {} is available again; resuming indexing", _es_index);
            _index_ready.store(true);
            return true;
        }
        return false;
    }

    // Index a text message, retrying briefly before giving up to the backlog.
    bool indexMessage(const MessageInfo &m, std::string *why) {
        if (indexReady() == false) {
            *why = "index unavailable at startup, not yet verified";
            return false;
        }
        *why = "elasticsearch index failed";
        for (int attempt = 0; attempt < kIndexAttempts; ++attempt) {
            const bool ok = ESInsert(_es, _es_index)
                                .append("message_id", m.message_id())
                                .append("chat_session_id", m.chat_session_id())
                                .append("user_id", m.sender().user_id())
                                .append("create_time", static_cast<Json::Int64>(m.timestamp()))
                                .append("content", m.content().text().content())
                                // Explicit document id: indexing the same
                                // message twice must overwrite, not duplicate.
                                .insert(m.message_id());
            if (ok) return true;
            LOG_WARN("{} indexing attempt {}/{} failed", m.message_id(),
                     attempt + 1, kIndexAttempts);
        }
        return false;
    }

    static constexpr int       kIndexAttempts          = 2;
    static constexpr int       kSystemicAbortThreshold = 5;
    static constexpr long long kIndexRecheckMs         = 30000;

    MessageTable::ptr           _messages;
    ChatSessionMemberTable::ptr _members;
    IndexBacklogTable::ptr      _backlog;

    std::shared_ptr<elasticlient::Client> _es;
    std::string                 _es_index;

    ServiceManager::ptr         _channels;
    std::string                 _user_service;
    Breaker                     _user_breaker;

    std::atomic<int>            _consecutive_systemic{0};
    std::atomic<bool>           _index_ready{true};
    std::atomic<long long>      _last_index_check_ms{0};
};

}  // namespace chat_im
