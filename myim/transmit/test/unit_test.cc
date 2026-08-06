// Local unit tests for the transmit service: no MySQL, no RabbitMQ, no network.
//
// The message-id derivation is the part of this service most worth testing
// exhaustively -- it is the whole of its idempotency story, and every property
// it needs is a property of a pure function. Several tests below do not check
// that the code works so much as that a specific INPUT is really part of the
// hash, because leaving one out is silent: the ids still look fine.
#include <gtest/gtest.h>
#include <set>
#include <string>

#include "logger.hpp"
#include "transmit_policy.hpp"

using namespace chat_im;

// ============================================================================
//  Derived message id
// ============================================================================

TEST(DeriveId, IsStableForTheSameInputs) {
    // The entire point. A resend -- by the user, or by brpc retrying after a
    // dropped connection -- must produce the same id, so that the UNIQUE
    // constraint on message_id in the storage service recognises the second
    // arrival as a repeat instead of storing it as a new message.
    const std::string a = deriveMessageId("s-1", "u-1", "c-1");
    const std::string b = deriveMessageId("s-1", "u-1", "c-1");
    EXPECT_EQ(a, b);
}

TEST(DeriveId, ChangesWithTheClientKey) {
    // Two genuinely different messages must not collapse into one. Sending the
    // same text twice on purpose is normal; deduplication is of the SEND, not of
    // the content.
    EXPECT_NE(deriveMessageId("s-1", "u-1", "c-1"),
              deriveMessageId("s-1", "u-1", "c-2"));
}

TEST(DeriveId, ChangesWithTheSender) {
    // ★ This assertion is about SAFETY, not uniqueness.
    //
    // client_msg_id is attacker-controlled. If the id were derived from it
    // alone, a client could compute any message id it liked and insert it first,
    // so the real message could never be stored -- not an overwrite (a unique
    // key collision fails the insert, it does not replace the row) but a denial.
    // Folding in the authenticated sender confines a client to colliding with
    // its own messages.
    EXPECT_NE(deriveMessageId("s-1", "u-1", "c-1"),
              deriveMessageId("s-1", "u-2", "c-1"));
}

TEST(DeriveId, ChangesWithTheSession) {
    // Forwarding a message reuses the client key in a different session; that
    // has to be a new message, not a repeat that gets swallowed.
    EXPECT_NE(deriveMessageId("s-1", "u-1", "c-1"),
              deriveMessageId("s-2", "u-1", "c-1"));
}

TEST(DeriveId, SeparatesFieldsSoConcatenationCannotCollide) {
    // ★ Without the '\0' separators, ("ab","c") and ("a","bc") hash the same
    // input -- a collision built by hand rather than found. Two users whose ids
    // happen to share a prefix boundary would be able to squat on each other's
    // message ids.
    EXPECT_NE(deriveMessageId("s", "ab", "c"),
              deriveMessageId("s", "a", "bc"));
    EXPECT_NE(deriveMessageId("ab", "c", "x"),
              deriveMessageId("a", "bc", "x"));
}

TEST(DeriveId, IsAlwaysStorableAndPathSafe) {
    // Turns two design constraints into assertions:
    //   · identifier columns are VARCHAR(64), and validateEnvelope() in the
    //     storage service dead-letters anything longer -- an oversized id would
    //     not be an error, it would be a message that silently vanishes;
    //   · ids end up in log lines and, elsewhere in the project, in filenames,
    //     so '/' and '.' must be impossible by construction rather than by
    //     filtering.
    const std::string inputs[] = {"", "x", std::string(200, 'z'),
                                  "s/../../etc/passwd", "\xff\xfe\x00 binary"};
    for (const auto &s : inputs) {
        for (const auto &u : inputs) {
            for (const auto &c : inputs) {
                const std::string id = deriveMessageId(s, u, c);
                EXPECT_EQ(id.size(), kDerivedIdHexLen);
                EXPECT_LE(id.size(), kMaxIdLen);
                for (char ch : id) {
                    const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                    EXPECT_TRUE(hex) << "id must be lowercase hex only, got: " << id;
                }
            }
        }
    }
}

TEST(DeriveId, DistinctInputsStayDistinctInBulk) {
    // Cheap sanity check on the truncation to 128 bits: 1000 distinct keys, no
    // collisions. Not a proof, but it would catch a derivation that accidentally
    // ignored one of its inputs.
    std::set<std::string> ids;
    for (int i = 0; i < 1000; ++i) {
        ids.insert(deriveMessageId("s-1", "u-1", "c-" + std::to_string(i)));
    }
    EXPECT_EQ(ids.size(), 1000u);
}

TEST(ChooseId, FallsBackToARandomIdWhenTheClientSendsNoKey) {
    // Compatibility with callers that predate client_msg_id. The message is
    // still sent; it simply has no idempotency protection, which the service
    // logs. What must NOT happen is that every such message derives the same id
    // from the empty string and they all collide into one.
    const std::string a = chooseMessageId("s-1", "u-1", "");
    const std::string b = chooseMessageId("s-1", "u-1", "");
    EXPECT_NE(a, b) << "an absent client key must not make all messages identical";
    EXPECT_FALSE(a.empty());
}

TEST(ChooseId, UsesTheDerivedIdWhenTheClientSendsAKey) {
    EXPECT_EQ(chooseMessageId("s-1", "u-1", "c-1"),
              deriveMessageId("s-1", "u-1", "c-1"));
}

// ============================================================================
//  Request validation
// ============================================================================

namespace {
NewMessageReq validReq() {
    NewMessageReq req;
    req.set_request_id("rid-1");
    req.set_user_id("u-1");
    req.set_chat_session_id("s-1");
    req.set_client_msg_id("c-1");
    req.mutable_content()->mutable_text()->set_content("hello");
    return req;
}
}  // namespace

TEST(Validate, AcceptsAWellFormedRequest) {
    std::string why;
    EXPECT_TRUE(validateNewMessageReq(validReq(), &why)) << why;
}

TEST(Validate, RejectsARequestThatNeverPassedAuthentication) {
    // user_id is filled in by the gateway after it resolves the login session.
    // Empty means the request did not go through authentication at all, and no
    // membership check downstream can mean anything without it. This is distinct
    // from "authenticated but not a member", which the service answers later.
    std::string why;
    NewMessageReq req = validReq();
    req.clear_user_id();
    EXPECT_FALSE(validateNewMessageReq(req, &why));
    EXPECT_FALSE(why.empty());
}

TEST(Validate, RejectsAMissingSession) {
    std::string why;
    NewMessageReq req = validReq();
    req.clear_chat_session_id();
    EXPECT_FALSE(validateNewMessageReq(req, &why));
}

TEST(Validate, RejectsOversizedIdentifiers) {
    // Identifier columns are VARCHAR(64) all the way down. Catching it here
    // names the field; letting MySQL catch it on the consumer side produces
    // "data too long for column" AFTER the sender was told the send succeeded.
    std::string why;
    for (int field = 0; field < 3; ++field) {
        NewMessageReq req = validReq();
        const std::string too_long(kMaxIdLen + 1, 'x');
        if (field == 0)      req.set_user_id(too_long);
        else if (field == 1) req.set_chat_session_id(too_long);
        else                 req.set_client_msg_id(too_long);
        EXPECT_FALSE(validateNewMessageReq(req, &why)) << "field " << field;
    }
}

TEST(Validate, RejectsAnEmptyOneof) {
    // proto3 parses a message with no oneof branch set perfectly well. Storing
    // it would produce a row nothing can render.
    std::string why;
    NewMessageReq req = validReq();
    req.mutable_content()->clear_body();
    EXPECT_FALSE(validateNewMessageReq(req, &why));
}

TEST(Validate, RejectsEmptyAndOversizedText) {
    std::string why;
    NewMessageReq empty = validReq();
    empty.mutable_content()->mutable_text()->set_content("");
    EXPECT_FALSE(validateNewMessageReq(empty, &why));

    // ⚠️ The oversized case guards a SILENT LOSS. Text lands in a MySQL TEXT
    // column; without this check the insert fails with 1406 on the consumer
    // side, which classifies as permanent, so the message is dead-lettered long
    // after the sender was told it was sent. Rejecting here turns that into an
    // error the sender can see and act on -- the same failure, moved from the
    // asynchronous leg to the synchronous one.
    NewMessageReq over = validReq();
    over.mutable_content()->mutable_text()->set_content(std::string(kMaxTextBytes + 1, 'x'));
    EXPECT_FALSE(validateNewMessageReq(over, &why));

    NewMessageReq at_limit = validReq();
    at_limit.mutable_content()->mutable_text()->set_content(std::string(kMaxTextBytes, 'x'));
    EXPECT_TRUE(validateNewMessageReq(at_limit, &why)) << why;
}

TEST(Validate, RejectsEmptyAndOversizedAttachmentIds) {
    std::string why;
    for (int type = 0; type < 3; ++type) {
        NewMessageReq empty = validReq();
        auto *ce = empty.mutable_content();
        if (type == 0)      ce->mutable_image()->set_file_id("");
        else if (type == 1) ce->mutable_file()->set_file_id("");
        else                ce->mutable_speech()->set_file_id("");
        EXPECT_FALSE(validateNewMessageReq(empty, &why)) << "type " << type;

        NewMessageReq over = validReq();
        auto *co = over.mutable_content();
        const std::string too_long(kMaxIdLen + 1, 'a');
        if (type == 0)      co->mutable_image()->set_file_id(too_long);
        else if (type == 1) co->mutable_file()->set_file_id(too_long);
        else                co->mutable_speech()->set_file_id(too_long);
        EXPECT_FALSE(validateNewMessageReq(over, &why)) << "type " << type;
    }
}

TEST(Validate, AcceptsAFileIdThisProjectWouldNotHaveGenerated) {
    // ★ The complement of the test above, and the more important half.
    //
    // A file_id whose SHAPE is unfamiliar is still accepted. The format belongs
    // to the file service; encoding it here would mean that renaming scheme over
    // there silently starts rejecting valid ids in THIS process, at runtime,
    // with an error pointing at the wrong service. This service asserts only
    // what the message pipeline can hold: a length.
    std::string why;
    NewMessageReq req = validReq();
    req.mutable_content()->mutable_image()->set_file_id("S3://bucket/Object_Key.v2");
    EXPECT_TRUE(validateNewMessageReq(req, &why)) << why;
}

TEST(Validate, RejectsANegativeFileSize) {
    std::string why;
    NewMessageReq req = validReq();
    auto *f = req.mutable_content()->mutable_file();
    f->set_file_id("f-1");
    f->set_file_name("report.pdf");
    f->set_file_size(-1);
    EXPECT_FALSE(validateNewMessageReq(req, &why));
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
