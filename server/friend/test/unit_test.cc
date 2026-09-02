// Tier 1: the friend service's pure rules. No MySQL, no brpc, no network.
//
// Two of these groups are load bearing rather than decorative:
//
//   PairKey     -- the derivation is what makes "one single session per pair" a
//                  database invariant. If it is not symmetric, the invariant
//                  silently stops holding and two sessions appear for one pair.
//   MemberList  -- it decides who ends up in a group. Every rule it enforces is
//                  one the reference implementation leaves to the client.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "friend_policy.hpp"
#include "logger.hpp"

using namespace chat_im;

namespace {

// Shaped like the ids this system actually mints: uuid() -> 22 chars,
// 8 hex + '-' + 8 hex + '-' + 4 hex.
std::string idOf(const std::string &tail4) {
    return "0123abcd-4567ef01-" + tail4;
}
const std::string kAlice = idOf("0001");
const std::string kBob   = idOf("0002");
const std::string kCarol = idOf("0003");

}  // namespace

// ============================================================================
//  Pair key
// ============================================================================

TEST(PairKey, IsSymmetric) {
    // The reason the whole design works: two instances handling the two
    // directions of a mutual friend request derive the same key.
    EXPECT_EQ(pairKey(kAlice, kBob), pairKey(kBob, kAlice));
}

TEST(PairKey, DistinguishesDifferentPairs) {
    EXPECT_NE(pairKey(kAlice, kBob), pairKey(kAlice, kCarol));
    EXPECT_NE(pairKey(kAlice, kBob), pairKey(kBob, kCarol));
}

TEST(PairKey, FitsTheColumn) {
    // VARCHAR(129) = 64 + 1 + 64. Real ids are 22 characters, so this is slack,
    // but the assertion is on the bound rather than on today's id length.
    EXPECT_LE(pairKey(kAlice, kBob).size(), 129u);
    EXPECT_NE(pairKey(kAlice, kBob).find(kPairSeparator), std::string::npos);
}

TEST(PairKey, SeparatorCannotOccurInsideAnId) {
    // The unambiguity of the key rests on this. If ids could contain '|',
    // ("a|b","c") and ("a","b|c") would collide -- a manufactured collision
    // between two different conversations.
    EXPECT_EQ(kAlice.find(kPairSeparator), std::string::npos);
    EXPECT_TRUE(validUserId(kAlice));
    EXPECT_FALSE(validUserId("0123abcd-4567ef01-00|1"));
}

TEST(PairKey, PeerIsTheOtherHalf) {
    const std::string pk = pairKey(kAlice, kBob);
    EXPECT_EQ(peerFromPairKey(pk, kAlice), kBob);
    EXPECT_EQ(peerFromPairKey(pk, kBob), kAlice);
}

TEST(PairKey, PeerIsEmptyForANonMember) {
    // Not merely a parse failure: this is how a caller learns it is not in the
    // session, without a second query.
    EXPECT_EQ(peerFromPairKey(pairKey(kAlice, kBob), kCarol), "");
}

TEST(PairKey, MalformedKeysAreRejectedRatherThanGuessed) {
    EXPECT_EQ(peerFromPairKey("", kAlice), "");
    EXPECT_EQ(peerFromPairKey(kAlice, kAlice), "");                  // no separator
    EXPECT_EQ(peerFromPairKey(kAlice + "|" + kBob + "|" + kCarol, kAlice), "");
}

// ============================================================================
//  Member list normalisation
// ============================================================================

TEST(MemberList, AddsTheCreatorWhenTheClientOmitsIt) {
    std::vector<std::string> out;
    ASSERT_EQ(normalizeMembers(kAlice, {kBob}, &out), MemberListResult::Ok);
    EXPECT_EQ(out.size(), 2u);
    EXPECT_NE(std::find(out.begin(), out.end(), kAlice), out.end());
}

TEST(MemberList, DoesNotDuplicateTheCreatorWhenTheClientIncludesIt) {
    std::vector<std::string> out;
    ASSERT_EQ(normalizeMembers(kAlice, {kAlice, kBob}, &out), MemberListResult::Ok);
    EXPECT_EQ(out.size(), 2u);
}

TEST(MemberList, CollapsesDuplicates) {
    // Would otherwise become a duplicate-key error at the last step of a
    // four-table write, after the session row is already in.
    std::vector<std::string> out;
    ASSERT_EQ(normalizeMembers(kAlice, {kBob, kBob, kCarol, kBob}, &out),
              MemberListResult::Ok);
    EXPECT_EQ(out.size(), 3u);
}

TEST(MemberList, IsDeterministicallyOrdered) {
    std::vector<std::string> a, b;
    ASSERT_EQ(normalizeMembers(kAlice, {kBob, kCarol}, &a), MemberListResult::Ok);
    ASSERT_EQ(normalizeMembers(kAlice, {kCarol, kBob}, &b), MemberListResult::Ok);
    EXPECT_EQ(a, b);
}

TEST(MemberList, RefusesAGroupOfOne) {
    // A group with only its creator in it is not a conversation.
    std::vector<std::string> out;
    EXPECT_EQ(normalizeMembers(kAlice, {}, &out), MemberListResult::TooFew);
    EXPECT_EQ(normalizeMembers(kAlice, {kAlice}, &out), MemberListResult::TooFew);
}

TEST(MemberList, RefusesAGroupOverTheLimit) {
    std::vector<std::string> requested;
    for (size_t i = 0; i < kMaxGroupMembers + 5; ++i) {
        char tail[8];
        snprintf(tail, sizeof(tail), "%04zx", i + 16);
        requested.push_back(idOf(tail));
    }
    std::vector<std::string> out;
    EXPECT_EQ(normalizeMembers(kAlice, requested, &out), MemberListResult::TooMany);
}

TEST(MemberList, AcceptsExactlyTheLimit) {
    std::vector<std::string> requested;
    // creator + (kMaxGroupMembers - 1) others == the limit
    for (size_t i = 0; i < kMaxGroupMembers - 1; ++i) {
        char tail[8];
        snprintf(tail, sizeof(tail), "%04zx", i + 16);
        requested.push_back(idOf(tail));
    }
    std::vector<std::string> out;
    ASSERT_EQ(normalizeMembers(kAlice, requested, &out), MemberListResult::Ok);
    EXPECT_EQ(out.size(), kMaxGroupMembers);
}

TEST(MemberList, RefusesTheWholeCallOnAMalformedId) {
    // ⚠️ Deliberately NOT "drop it and carry on", which is the right rule for a
    // batch profile read. Here the caller is stating who is to be in the group.
    std::vector<std::string> out;
    EXPECT_EQ(normalizeMembers(kAlice, {kBob, "not-an-id"}, &out),
              MemberListResult::MalformedId);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(normalizeMembers("not-an-id", {kBob}, &out),
              MemberListResult::MalformedId);
}

// ============================================================================
//  Validation
// ============================================================================

TEST(Policy, GroupNameAllowsChineseAndEmoji) {
    EXPECT_TRUE(validGroupName("周末爬山"));
    EXPECT_TRUE(validGroupName("team \xF0\x9F\x9A\x80"));
}

TEST(Policy, GroupNameIsMeasuredInCodePointsNotBytes) {
    // 32 Chinese characters are 96 bytes in utf8mb4 and must be accepted; 33
    // must not. A byte-based check would reject at 11 characters.
    std::string thirty_two, thirty_three;
    for (int i = 0; i < 32; ++i) thirty_two += "山";
    thirty_three = thirty_two + "山";
    EXPECT_EQ(thirty_two.size(), 96u);
    EXPECT_TRUE(validGroupName(thirty_two));
    EXPECT_FALSE(validGroupName(thirty_three));
}

TEST(Policy, GroupNameRejectsEmptyControlCharsAndEdgeWhitespace) {
    EXPECT_FALSE(validGroupName(""));
    EXPECT_FALSE(validGroupName("team\nadmin"));   // log-line forgery
    EXPECT_FALSE(validGroupName(std::string("team\0x", 6)));
    EXPECT_FALSE(validGroupName(" team"));
    EXPECT_FALSE(validGroupName("team "));
}

TEST(Policy, GroupNameRejectsMalformedUtf8) {
    EXPECT_FALSE(validGroupName("\xC3"));          // truncated
    EXPECT_FALSE(validGroupName("\xC0\xAF"));      // overlong '/'
    EXPECT_FALSE(validGroupName("\xED\xA0\x80"));  // surrogate half
}

TEST(Policy, IdShapesAreTheProjectWideOnes) {
    EXPECT_TRUE(validUserId(kAlice));
    EXPECT_TRUE(validChatSessionId(kAlice));
    EXPECT_TRUE(validEventId(kAlice));
    EXPECT_FALSE(validUserId(""));
    EXPECT_FALSE(validUserId("0123abcd-4567ef01-000"));   // too short
    EXPECT_FALSE(validUserId("0123abcd-4567ef01-00011")); // too long
    EXPECT_FALSE(validUserId("0123abcdX4567ef01-0001")); // dash in the wrong place
    EXPECT_FALSE(validUserId("../../etc/passwd"));
}

TEST(Policy, LoginSessionShapeIsCheckedBeforeAnyRpcIsSpent) {
    EXPECT_TRUE(validLoginSessionId(std::string(48, 'a')));
    EXPECT_FALSE(validLoginSessionId(std::string(47, 'a')));
    EXPECT_FALSE(validLoginSessionId(std::string(48, 'A')));  // uppercase hex
    EXPECT_FALSE(validLoginSessionId(std::string(48, 'g')));
    EXPECT_FALSE(validLoginSessionId(""));
}

TEST(Policy, PageAndSearchSizesMustBeBoundedByTheCaller) {
    EXPECT_FALSE(validPageSize(0));
    EXPECT_FALSE(validPageSize(-1));
    EXPECT_TRUE(validPageSize(1));
    EXPECT_TRUE(validPageSize(kMaxPageSize));
    EXPECT_FALSE(validPageSize(kMaxPageSize + 1));

    EXPECT_FALSE(validSearchSize(0));
    EXPECT_TRUE(validSearchSize(kMaxSearchSize));
    EXPECT_FALSE(validSearchSize(kMaxSearchSize + 1));
}

TEST(Policy, PageSizeStaysUnderTheUserServiceBatchLimit) {
    // ★ A cross-service constraint asserted locally: one page of any list here
    // is resolved with exactly one GetMultiUserInfo call, and that RPC refuses
    // batches over 100. If someone raises kMaxPageSize past that, this fails
    // here instead of at the largest page in production.
    EXPECT_LE(kMaxPageSize, 100);
    EXPECT_LE(static_cast<int>(kMaxGroupMembers), 1000);
}

TEST(Policy, SearchKeywordIsBoundedAndWellFormed) {
    EXPECT_TRUE(validSearchKeyword("老王"));
    EXPECT_FALSE(validSearchKeyword(""));
    EXPECT_FALSE(validSearchKeyword(std::string(kMaxSearchKeyword + 1, 'a')));
    EXPECT_FALSE(validSearchKeyword("a\nb"));
    EXPECT_FALSE(validSearchKeyword("\xED\xA0\x80"));
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
