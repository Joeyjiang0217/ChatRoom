// Local unit tests for the message service: no MySQL, no Elasticsearch, no
// RabbitMQ, no network. Everything exercised here is a pure decision function,
// which is the reason those functions were split out of the I/O code in the
// first place.
#include <gtest/gtest.h>
#include <string>
#include <odb/exceptions.hxx>
#include <odb/mysql/exceptions.hxx>

#include "breaker.hpp"
#include "logger.hpp"
#include "mysql.hpp"
#include "message_policy.hpp"

using namespace chat_im;

// ============================================================================
//  Page size clamping -- a list endpoint must not let the caller set the limit
// ============================================================================

TEST(PageSize, UnsetFallsBackToDefault) {
    // proto3 cannot distinguish "0" from "field absent", so 0 must mean
    // "default", not "reject" -- omitting a page size is not a mistake.
    EXPECT_EQ(clampPageSize(0), kDefaultPageSize);
    EXPECT_EQ(clampPageSize(-5), kDefaultPageSize);
}

TEST(PageSize, HonoursReasonableRequests) {
    EXPECT_EQ(clampPageSize(1), 1);
    EXPECT_EQ(clampPageSize(50), 50);
    EXPECT_EQ(clampPageSize(kMaxPageSize), kMaxPageSize);
}

TEST(PageSize, CapIsEnforcedServerSide) {
    // The whole point: the ceiling lives where a caller cannot bypass it.
    EXPECT_EQ(clampPageSize(kMaxPageSize + 1), kMaxPageSize);
    EXPECT_EQ(clampPageSize(1000000), kMaxPageSize);
}

// ============================================================================
//  Type discriminator derived from the oneof, never trusted from the sender
// ============================================================================

TEST(MessageType, DerivedFromOneofBranch) {
    MessageContent c;
    MessageType t;

    c.mutable_text()->set_content("hi");
    ASSERT_TRUE(deriveMessageType(c, &t));
    EXPECT_EQ(t, MessageType::TEXT);

    c.mutable_image()->set_file_id("f1");
    ASSERT_TRUE(deriveMessageType(c, &t));
    EXPECT_EQ(t, MessageType::IMAGE);

    c.mutable_file()->set_file_id("f2");
    ASSERT_TRUE(deriveMessageType(c, &t));
    EXPECT_EQ(t, MessageType::FILE);

    c.mutable_speech()->set_file_id("f3");
    ASSERT_TRUE(deriveMessageType(c, &t));
    EXPECT_EQ(t, MessageType::SPEECH);
}

TEST(MessageType, EmptyContentHasNoType) {
    MessageContent c;
    MessageType t;
    EXPECT_FALSE(deriveMessageType(c, &t));
}

// ============================================================================
//  Poison-message detection
// ============================================================================

namespace {
// A minimal envelope that passes validation, so each test can break exactly one
// thing and attribute the rejection to it.
MessageEnvelope validEnvelope() {
    MessageEnvelope env;
    env.set_request_id("req-1");
    MessageInfo *m = env.mutable_message();
    m->set_message_id("m-1");
    m->set_chat_session_id("s-1");
    m->set_timestamp(1700000000000);  // ms since epoch, per MessageInfo.timestamp
    m->mutable_sender()->set_user_id("u-1");
    m->mutable_content()->mutable_text()->set_content("hello");
    return env;
}
}  // namespace

TEST(Validate, AcceptsAWellFormedMessage) {
    std::string why;
    EXPECT_EQ(validateEnvelope(validEnvelope(), &why), ConsumeResult::Ok) << why;
}

TEST(Validate, ParsingSuccessfullyIsNotTheSameAsBeingValid) {
    // proto3 has no `required`, so an almost-empty payload deserializes fine.
    // Storing it would create a row no query returns and no user can see, and
    // redelivering it reproduces the failure forever -- poison, not transient.
    MessageEnvelope env;
    env.mutable_message()->set_message_id("m-1");
    std::string why;
    EXPECT_EQ(validateEnvelope(env, &why), ConsumeResult::Reject);
    EXPECT_FALSE(why.empty());
}

TEST(Validate, RejectsMissingIdentifiers) {
    std::string why;

    MessageEnvelope no_mid = validEnvelope();
    no_mid.mutable_message()->clear_message_id();
    EXPECT_EQ(validateEnvelope(no_mid, &why), ConsumeResult::Reject);

    MessageEnvelope no_ssid = validEnvelope();
    no_ssid.mutable_message()->clear_chat_session_id();
    EXPECT_EQ(validateEnvelope(no_ssid, &why), ConsumeResult::Reject);

    MessageEnvelope no_sender = validEnvelope();
    no_sender.mutable_message()->mutable_sender()->clear_user_id();
    EXPECT_EQ(validateEnvelope(no_sender, &why), ConsumeResult::Reject);

    MessageEnvelope no_ts = validEnvelope();
    no_ts.mutable_message()->set_timestamp(0);
    EXPECT_EQ(validateEnvelope(no_ts, &why), ConsumeResult::Reject);
}

TEST(Validate, RejectsUnrenderableBodies) {
    std::string why;

    MessageEnvelope empty_text = validEnvelope();
    empty_text.mutable_message()->mutable_content()->mutable_text()->set_content("");
    EXPECT_EQ(validateEnvelope(empty_text, &why), ConsumeResult::Reject);

    // An attachment message whose file reference is missing can never be
    // displayed; there is nothing to retry towards.
    for (int kind = 0; kind < 3; ++kind) {
        MessageEnvelope env = validEnvelope();
        auto *c = env.mutable_message()->mutable_content();
        if (kind == 0)      c->mutable_image()->set_file_id("");
        else if (kind == 1) c->mutable_file()->set_file_id("");
        else                c->mutable_speech()->set_file_id("");
        EXPECT_EQ(validateEnvelope(env, &why), ConsumeResult::Reject) << "kind=" << kind;
    }
}

TEST(Validate, RejectsOversizedIdentifiers) {
    // The id columns are VARCHAR(64). Catching it here names the offending
    // field; letting MySQL catch it yields "data too long for column 'user_id'"
    // with no indication of which message or why. Poison either way -- the value
    // is in the message and will be just as long next time.
    std::string why;
    MessageEnvelope env = validEnvelope();
    env.mutable_message()->set_chat_session_id(std::string(kMaxIdLen + 1, 'x'));
    EXPECT_EQ(validateEnvelope(env, &why), ConsumeResult::Reject);

    MessageEnvelope ok = validEnvelope();
    ok.mutable_message()->set_chat_session_id(std::string(kMaxIdLen, 'x'));
    EXPECT_EQ(validateEnvelope(ok, &why), ConsumeResult::Ok) << why;
}

TEST(Validate, AcceptsAttachmentMessagesCarryingOnlyAnId) {
    // Attachments travel as an id, never as bytes: the client uploads to the
    // file service first. A file message with an id and no payload is the
    // NORMAL case here, not a truncated one.
    std::string why;
    MessageEnvelope env = validEnvelope();
    auto *f = env.mutable_message()->mutable_content()->mutable_file();
    f->set_file_id("f-abc");
    f->set_file_name("report.pdf");
    f->set_file_size(2048);
    EXPECT_EQ(validateEnvelope(env, &why), ConsumeResult::Ok) << why;
}

TEST(Validate, RejectsAnOversizedTextBody) {
    // Guards a SILENT LOSS, not a cosmetic limit. Without this check the body
    // reaches MySQL, the insert fails with 1406 (data too long), that classifies
    // as a permanent Reject, and the message is dead-lettered -- after the sender
    // has already been told the send succeeded. The message is not rejected, it
    // disappears.
    std::string why;
    MessageEnvelope over = validEnvelope();
    over.mutable_message()->mutable_content()->mutable_text()
        ->set_content(std::string(kMaxTextBytes + 1, 'x'));
    EXPECT_EQ(validateEnvelope(over, &why), ConsumeResult::Reject);
    EXPECT_FALSE(why.empty()) << "the dead-letter queue carries no reason of its own";

    MessageEnvelope at_limit = validEnvelope();
    at_limit.mutable_message()->mutable_content()->mutable_text()
        ->set_content(std::string(kMaxTextBytes, 'x'));
    EXPECT_EQ(validateEnvelope(at_limit, &why), ConsumeResult::Ok) << why;
}

TEST(Validate, RejectsAnOversizedFileIdButNotAnUnfamiliarlyShapedOne) {
    // Same silent-loss failure as above: file_id is VARCHAR(64), and an
    // oversized value only surfaces as a driver error naming a column.
    std::string why;
    for (int type = 0; type < 3; ++type) {
        MessageEnvelope env = validEnvelope();
        auto *c = env.mutable_message()->mutable_content();
        const std::string too_long(kMaxIdLen + 1, 'a');
        if (type == 0)      c->mutable_image()->set_file_id(too_long);
        else if (type == 1) c->mutable_file()->set_file_id(too_long);
        else                c->mutable_speech()->set_file_id(too_long);
        EXPECT_EQ(validateEnvelope(env, &why), ConsumeResult::Reject)
            << "oversized file_id must be caught for every attachment type";
    }

    // ★ The complement, and the point of the test's name: a file_id that does
    // not look like one this project generates is still ACCEPTED. The id format
    // belongs to the file service; encoding it here would mean a naming change
    // over there silently starts rejecting valid ids in this process, at
    // runtime, with an error pointing at the wrong service. This service asserts
    // only what its own column can hold.
    MessageEnvelope alien = validEnvelope();
    alien.mutable_message()->mutable_content()->mutable_image()
        ->set_file_id("S3://bucket/Object_Key.v2");
    EXPECT_EQ(validateEnvelope(alien, &why), ConsumeResult::Ok) << why;
}

// ============================================================================
//  Cursor ordering -- the same-second collision is the whole point
// ============================================================================

namespace {
MsgCursor cursorAt(long long t, const std::string &mid) {
    MsgCursor c;
    c.set_create_time(t);
    c.set_message_id(mid);
    return c;
}
}  // namespace

TEST(Cursor, OrdersByTimeWhenTimesDiffer) {
    const MsgCursor c = cursorAt(1000, "m-50");
    EXPECT_TRUE(isOlderThanCursor(999, "m-99", c));
    EXPECT_FALSE(isOlderThanCursor(1001, "m-00", c));
}

TEST(Cursor, BreaksTiesByMessageIdWhenTimestampsMatch) {
    // create_time is not unique, so ordering on it alone is not a total order,
    // and paging over a non-total order either skips or repeats every message
    // sharing the cursor's timestamp. This is the assertion guarding that.
    //
    // Still required after timestamps moved to milliseconds: finer resolution
    // makes ties rarer, not impossible, and a correctness bug that is merely
    // rare passes every test run before appearing in the busiest conversations.
    const MsgCursor c = cursorAt(1000, "m-50");
    EXPECT_TRUE(isOlderThanCursor(1000, "m-49", c));   // same instant, smaller id
    EXPECT_FALSE(isOlderThanCursor(1000, "m-51", c));  // same instant, larger id
    EXPECT_FALSE(isOlderThanCursor(1000, "m-50", c));  // the cursor row itself
}

TEST(Cursor, PagingMessagesSharingATimestampLosesNothing) {
    // Five messages on one timestamp, paged three at a time. A cursor on time
    // alone would either drop m-1/m-2 or hand back m-3..m-5 twice.
    const std::vector<std::string> ids = {"m-1", "m-2", "m-3", "m-4", "m-5"};
    const long long shared_ts = 1000;

    std::vector<std::string> page1;
    for (auto it = ids.rbegin(); it != ids.rend() && page1.size() < 3; ++it)
        page1.push_back(*it);
    ASSERT_EQ(page1, (std::vector<std::string>{"m-5", "m-4", "m-3"}));

    const MsgCursor c = cursorAt(shared_ts, page1.back());
    std::vector<std::string> page2;
    for (auto it = ids.rbegin(); it != ids.rend(); ++it)
        if (isOlderThanCursor(shared_ts, *it, c)) page2.push_back(*it);

    EXPECT_EQ(page2, (std::vector<std::string>{"m-2", "m-1"}));  // no gap, no repeat
}

// ============================================================================
//  UTF-8 safe truncation
// ============================================================================

TEST(Truncate, LeavesShortStringsAlone) {
    EXPECT_EQ(truncateUtf8("report.pdf", 128), "report.pdf");
    EXPECT_EQ(truncateUtf8("", 128), "");
}

TEST(Truncate, NeverSplitsAMultiByteCharacter) {
    // "中文" is 6 bytes (3 each). Cutting at 4 would land inside the second
    // character and produce invalid UTF-8, which MySQL refuses to store and
    // protobuf refuses to serialize -- so the truncation must back up to a
    // character boundary instead of silently corrupting the value.
    const std::string s = "中文";
    ASSERT_EQ(s.size(), 6u);
    EXPECT_EQ(truncateUtf8(s, 4), "中");
    EXPECT_EQ(truncateUtf8(s, 3), "中");
    EXPECT_EQ(truncateUtf8(s, 2), "");
    EXPECT_EQ(truncateUtf8(s, 6), s);
}

TEST(Truncate, HandlesFourByteCharacters) {
    // Emoji are 4 bytes each -- the case that makes MySQL's "utf8" (really
    // utf8mb3) unusable for chat, and the longest sequence truncation has to
    // step back over.
    const std::string s = "a\xF0\x9F\x98\x82";  // 'a' + U+1F602
    ASSERT_EQ(s.size(), 5u);
    EXPECT_EQ(truncateUtf8(s, 5), s);
    for (size_t cut = 1; cut <= 4; ++cut)
        EXPECT_EQ(truncateUtf8(s, cut), "a") << "cut=" << cut;
}

// ============================================================================
//  MySQL failure classification
// ============================================================================

TEST(DbClassify, DuplicateIsItsOwnCategoryNotAFailure) {
    // 1062 must not be hard-coded as "success" down here: for the message table
    // it means "already stored" and makes redelivery idempotent, but that is
    // the caller's interpretation, not a property of the error.
    EXPECT_EQ(classifyMysqlError(kErrDupEntry), DbResult::Duplicate);
}

TEST(DbClassify, TransientErrorsAreRetryable) {
    EXPECT_EQ(classifyMysqlError(kErrLockDeadlock), DbResult::Retry);
    EXPECT_EQ(classifyMysqlError(kErrLockWaitTimeout), DbResult::Retry);
    EXPECT_EQ(classifyMysqlError(kErrTooManyConns), DbResult::Retry);
    // The one that actually happens in production: an idle pooled connection
    // reaped by the server's wait_timeout. Fine all evening, fails on the first
    // request of the morning, works again on retry.
    EXPECT_EQ(classifyMysqlError(kErrServerGone), DbResult::Retry);
    EXPECT_EQ(classifyMysqlError(kErrServerLost), DbResult::Retry);
}

TEST(DbClassify, BadDataIsNeverRetried) {
    EXPECT_EQ(classifyMysqlError(kErrDataTooLong), DbResult::Reject);
    // 1366 is what a 4-byte character hits on a utf8mb3 connection -- i.e. what
    // sending an emoji through the reference configuration produces.
    EXPECT_EQ(classifyMysqlError(kErrWrongValue), DbResult::Reject);
}

TEST(DbClassify, SchemaProblemsAreNeitherRetriedNorDeadLettered) {
    // These fail for EVERY row, so retrying spins forever and dead-lettering
    // quietly pours a day of production traffic into the DLQ. The only correct
    // response is to fail loudly, which is why they get their own category.
    EXPECT_EQ(classifyMysqlError(kErrNoSuchTable), DbResult::Systemic);
    EXPECT_EQ(classifyMysqlError(kErrBadField), DbResult::Systemic);
}

TEST(DbClassify, UnknownErrorsDefaultToNotRetrying) {
    // Retrying an unrecognised error risks an infinite loop; refusing it risks
    // one lost message. The cheaper mistake wins.
    EXPECT_EQ(classifyMysqlError(9999), DbResult::Reject);
}

TEST(DbClassify, RecoverableOdbExceptionsMapToRetry) {
    // ODB models exactly this distinction with a `recoverable` base class --
    // which a catch(std::exception&) swallows whole.
    EXPECT_EQ(classifyDbException(odb::deadlock()), DbResult::Retry);
    EXPECT_EQ(classifyDbException(odb::timeout()), DbResult::Retry);
    EXPECT_EQ(classifyDbException(odb::connection_lost()), DbResult::Retry);
}

TEST(DbClassify, MysqlExceptionFallsThroughToErrnoClassification) {
    // message_id is a SECONDARY unique index rather than the object id, so a
    // collision on it arrives as a plain database_exception carrying 1062 --
    // not as odb::object_already_persistent, which only covers the object id.
    odb::mysql::database_exception dup(kErrDupEntry, "23000", "Duplicate entry");
    EXPECT_EQ(classifyDbException(dup), DbResult::Duplicate);

    odb::mysql::database_exception gone(kErrServerGone, "HY000", "server has gone away");
    EXPECT_EQ(classifyDbException(gone), DbResult::Retry);
}

TEST(DbClassify, UnrelatedExceptionsAreNotRetried) {
    EXPECT_EQ(classifyDbException(std::runtime_error("boom")), DbResult::Reject);
}

// ============================================================================
//  Retry policy
// ============================================================================

TEST(RetryPolicy, FirstRetryDoesNotWait) {
    // A deadlock is already resolved by the time control gets here -- InnoDB
    // rolled the other transaction back -- so sleeping first would waste the
    // window rather than protect it.
    EXPECT_EQ(dbRetryBackoffMs(0), 0);
}

TEST(RetryPolicy, BackoffGrowsThenReportsExhaustion) {
    EXPECT_GT(dbRetryBackoffMs(1), 0);
    EXPECT_GT(dbRetryBackoffMs(2), dbRetryBackoffMs(1));
    EXPECT_EQ(dbRetryBackoffMs(kDbMaxAttempts), -1);
}

TEST(RetryPolicy, TotalBackoffStaysFarBelowTheHeartbeatInterval) {
    // These sleeps run on the AMQP event-loop thread, so while they block, no
    // heartbeat is being sent either. Local retry is therefore only ever a
    // millisecond-scale tool; anything needing seconds has to go back to the
    // queue instead.
    int total = 0;
    for (int i = 0; i < kDbMaxAttempts; ++i) total += dbRetryBackoffMs(i);
    EXPECT_LT(total, 1000);
}

TEST(RetryPolicy, NonTransientVerdictsReturnImmediately) {
    // A Reject must not burn the full backoff budget proving that bad data is
    // still bad.
    int calls = 0;
    const DbResult r = withDbRetry([&]() { ++calls; return DbResult::Reject; }, "test");
    EXPECT_EQ(r, DbResult::Reject);
    EXPECT_EQ(calls, 1);
}

TEST(RetryPolicy, TransientVerdictsAreRetriedThenEscalated) {
    int calls = 0;
    const DbResult r = withDbRetry([&]() { ++calls; return DbResult::Retry; }, "test");
    // Still Retry after exhausting the local budget: the caller escalates it to
    // the queue rather than treating it as final.
    EXPECT_EQ(r, DbResult::Retry);
    EXPECT_EQ(calls, kDbMaxAttempts);
}

TEST(RetryPolicy, StopsAsSoonAsAnAttemptSucceeds) {
    int calls = 0;
    const DbResult r = withDbRetry([&]() {
        return (++calls < 2) ? DbResult::Retry : DbResult::Ok;
    }, "test");
    EXPECT_EQ(r, DbResult::Ok);
    EXPECT_EQ(calls, 2);
}

// ============================================================================
//  Circuit breaker
// ============================================================================
//
// Every case below drives the clock by hand. A breaker tested by really waiting
// out its cooldown is a test that either takes seconds or is flaky, and the
// interesting states -- half-open, the single probe, a probe that fails -- are
// the ones hardest to hit by timing.

namespace {
// A clock the test moves itself.
struct FakeClock {
    long long now = 0;
    Breaker::Clock fn() { return [this]() { return now; }; }
};
}  // namespace

TEST(CircuitBreaker, StartsClosedAndStaysClosedWhileCallsSucceed) {
    FakeClock clock;
    Breaker b("test", 3, 1000, clock.fn());
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(b.allow());
        b.onSuccess();
    }
    EXPECT_EQ(b.state(), Breaker::State::Closed);
}

TEST(CircuitBreaker, OpensOnlyAfterTheThresholdIsReached) {
    FakeClock clock;
    Breaker b("test", 3, 1000, clock.fn());

    b.allow(); b.onFailure();
    b.allow(); b.onFailure();
    EXPECT_EQ(b.state(), Breaker::State::Closed) << "two failures is below the threshold";
    EXPECT_TRUE(b.allow());

    b.onFailure();
    EXPECT_EQ(b.state(), Breaker::State::Open);
}

TEST(CircuitBreaker, CountsConsecutiveFailuresNotLifetimeOnes) {
    FakeClock clock;
    Breaker b("test", 3, 1000, clock.fn());
    // A service that fails occasionally over a long life must not eventually
    // trip on the sum of unrelated failures.
    for (int i = 0; i < 20; ++i) {
        b.allow(); b.onFailure();
        b.allow(); b.onFailure();
        b.allow(); b.onSuccess();
    }
    EXPECT_EQ(b.state(), Breaker::State::Closed);
}

TEST(CircuitBreaker, AnOpenBreakerRefusesWithoutCallingAnything) {
    FakeClock clock;
    Breaker b("test", 2, 1000, clock.fn());
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();
    ASSERT_EQ(b.state(), Breaker::State::Open);

    // The whole point: no call goes out, and the answer costs nothing.
    for (int i = 0; i < 100; ++i) EXPECT_FALSE(b.allow());

    clock.now += 999;
    EXPECT_FALSE(b.allow()) << "the cooldown has not elapsed yet";
}

TEST(CircuitBreaker, LetsExactlyOneProbeThroughAfterTheCooldown) {
    FakeClock clock;
    Breaker b("test", 2, 1000, clock.fn());
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();

    clock.now += 1000;
    EXPECT_TRUE(b.allow()) << "the first caller after the cooldown is the probe";
    EXPECT_EQ(b.state(), Breaker::State::HalfOpen);
    // Everyone else keeps failing fast until the probe reports back. Releasing
    // the whole backlog at once is how a recovering service gets knocked over
    // by the stampede that was waiting for it.
    for (int i = 0; i < 10; ++i) EXPECT_FALSE(b.allow());
}

TEST(CircuitBreaker, ASuccessfulProbeClosesTheBreaker) {
    FakeClock clock;
    Breaker b("test", 2, 1000, clock.fn());
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();

    clock.now += 1000;
    ASSERT_TRUE(b.allow());
    b.onSuccess();

    EXPECT_EQ(b.state(), Breaker::State::Closed);
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(b.allow());
}

TEST(CircuitBreaker, AFailedProbeReopensWithAFreshCooldown) {
    FakeClock clock;
    Breaker b("test", 2, 1000, clock.fn());
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();

    clock.now += 1000;
    ASSERT_TRUE(b.allow());
    b.onFailure();  // still down

    EXPECT_EQ(b.state(), Breaker::State::Open);
    // The cooldown restarts from the failed probe, not from the original trip:
    // otherwise every subsequent call would be let through as a probe.
    EXPECT_FALSE(b.allow());
    clock.now += 999;
    EXPECT_FALSE(b.allow());
    clock.now += 1;
    EXPECT_TRUE(b.allow());
}

TEST(CircuitBreaker, OneFailureDoesNotReopenAJustClosedBreaker) {
    FakeClock clock;
    Breaker b("test", 3, 1000, clock.fn());
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();
    b.allow(); b.onFailure();
    ASSERT_EQ(b.state(), Breaker::State::Open);

    clock.now += 1000;
    ASSERT_TRUE(b.allow());
    b.onSuccess();  // closed, and the failure count reset with it

    b.allow(); b.onFailure();
    EXPECT_EQ(b.state(), Breaker::State::Closed)
        << "after closing, the full threshold must be reached again";
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
