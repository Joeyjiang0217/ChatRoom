#pragma once
// The transmit service: one RPC, the synchronous half of sending a message.
//
// Six steps, and the ORDER of the middle four is the design:
//
//   1. stamp the clock          before any I/O
//   2. validate the request     cheapest rejection first
//   3. look up session members  authorization AND delivery targets, one query
//   4. assemble the message     derived id, so a retry is harmless
//   5. publish to the queue     the one side effect
//   6. answer                   message + recipients
//
// What is NOT here: no call to the user service, no file upload, no database
// write, no WebSocket. The service owns no table; it reads one that belongs to
// the friend service, and it writes nothing but a queue message.
#include <memory>
#include <string>

#include <brpc/server.h>

#include "logger.hpp"
#include "mq.hpp"
#include "session_member_table.hpp"
#include "transmit.pb.h"
#include "transmit_policy.hpp"
#include "utils.hpp"

namespace chat_im {

class TransmitServiceImpl : public MsgTransmitService {
public:
    TransmitServiceImpl(const ChatSessionMemberTable::ptr &members,
                        const MQClient::ptr &mq_client,
                        const std::string &exchange,
                        const std::string &routing_key)
        : _members(members), _mq(mq_client), _exchange(exchange),
          _routing_key(routing_key) {}

    void GetTransmitTarget(::google::protobuf::RpcController *controller,
                           const ::chat_im::NewMessageReq *request,
                           ::chat_im::GetTransmitTargetRsp *response,
                           ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);

        // --- 1. read the clock, before anything that can block ------------
        //
        // ★ Not later, when the message is assembled. Every microsecond between
        // "the request arrived" and "the clock was read" is variable delay that
        // can reorder two messages relative to the order they actually arrived:
        // if one request's member lookup takes 80ms and the next one's takes 5,
        // the first can end up with the LATER timestamp. The reference
        // implementation reads the clock after a full round trip to the user
        // service, which makes that inversion easy rather than unlikely.
        //
        // Milliseconds, not seconds -- see MessageInfo.timestamp in base.proto
        // for why, and for what this still does not guarantee.
        const long long now = nowMs();

        const std::string &rid = request->request_id();
        auto fail = [response, &rid](const std::string &errmsg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(errmsg);
        };

        // --- 2. validate ---------------------------------------------------
        std::string why;
        if (validateNewMessageReq(*request, &why) == false) {
            LOG_ERROR("{} rejected malformed send: {}", rid, why);
            return fail(why);
        }

        const std::string &uid  = request->user_id();
        const std::string &ssid = request->chat_session_id();

        // --- 3. one query, two answers -------------------------------------
        //
        // ★ The membership of a session says both who may post and who should
        // receive, and the reference implementation runs exactly this query and
        // then uses only the second half. The cost of the omission is that any
        // logged-in user who learns a chat_session_id can post into a group they
        // do not belong to -- persisted, and pushed to every real member.
        const MemberList members = _members->listMembers(ssid);

        // Three outcomes, and "could not check" is its own. The reference
        // implementation's member lookup returns an empty vector on error,
        // indistinguishable from an empty session, and nothing downstream looks:
        // a database blip becomes success=true with nobody to deliver to. The
        // sender is told it worked, the message is persisted, and not one
        // recipient is notified -- with a 100% success rate on the dashboard.
        if (members.ok() == false) {
            LOG_ERROR("{} cannot verify membership of {}: refusing the send", rid, ssid);
            // Distinct wording from the denial below, because the correct client
            // reaction is the opposite: this one should be retried.
            return fail("chat session membership is temporarily unavailable");
        }
        if (members.contains(uid) == false) {
            LOG_WARN("{} user {} may not post to session {}", rid, uid, ssid);
            // Deliberately vague, and identical whether the session is empty,
            // absent, or simply not theirs: a caller that can tell those apart
            // can enumerate which session ids exist.
            return fail("not authorized for this chat session");
        }

        // --- 4. assemble ----------------------------------------------------
        MessageEnvelope envelope;
        envelope.set_request_id(rid);
        MessageInfo *msg = envelope.mutable_message();
        msg->set_message_id(chooseMessageId(ssid, uid, request->client_msg_id()));
        msg->set_chat_session_id(ssid);
        msg->set_timestamp(now);
        // user_id only. No nickname, no avatar, and no call to the user service
        // to fetch them -- see GetTransmitTargetRsp.message in transmit.proto.
        msg->mutable_sender()->set_user_id(uid);
        msg->mutable_content()->CopyFrom(request->content());

        if (request->client_msg_id().empty()) {
            LOG_WARN("{} message {} has no client_msg_id: a resend will be stored twice",
                     rid, msg->message_id());
        }

        // --- 5. publish: the one irreversible step ---------------------------
        //
        // Last, deliberately. Everything that can refuse the message has already
        // run, so a rejection above leaves nothing behind -- no queue entry, no
        // row, nothing to compensate for.
        //
        // ⚠️ What a `true` here does and does not mean: the message was handed to
        // the local AMQP library and marked persistent, so a broker restart will
        // not lose it. It does NOT mean the broker has it. That gap needs
        // publisher confirms, which are not implemented (notes/16-transmite.md
        // §八.2) -- the honest description of this path is at-least-once from
        // the broker onwards, best-effort before it.
        if (_mq->publish(_exchange, envelope.SerializeAsString(), _routing_key) == false) {
            LOG_ERROR("{} failed to publish message {}", rid, msg->message_id());
            // Reported as a failure even though delivery targets were computed
            // successfully: a message nobody will store is not sent. Returning
            // success with a target list would push it to everyone online and
            // lose it for everyone else, permanently and invisibly.
            return fail("failed to queue the message for storage");
        }

        // --- 6. answer -------------------------------------------------------
        response->set_request_id(rid);
        response->set_success(true);
        response->mutable_message()->CopyFrom(*msg);
        for (const auto &id : members.ids) {
            response->add_target_id_list(id);
        }
        LOG_DEBUG("{} message {} queued for session {} ({} recipients)",
                  rid, msg->message_id(), ssid, members.ids.size());
    }

private:
    ChatSessionMemberTable::ptr _members;
    MQClient::ptr _mq;
    std::string   _exchange;
    std::string   _routing_key;
};

}  // namespace chat_im
