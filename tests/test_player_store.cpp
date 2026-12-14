// The per-player state store (T12b, D8, D29).
//
// The verification the task asks for: a guest session survives a simulated restart and comes
// back as the same player. Plus the things that make that true rather than accidental - the
// metadata record being written first, the legacy key being ignored, and two players not
// overwriting each other.

#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

#include "player_store.h"
#include "test_harness.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::FileStateWriter;
using lootlocker::IStateWriter;
using lootlocker::NullStateWriter;
using lootlocker::Session;
using lootlocker::core::PlayerRecord;
using lootlocker::core::PlayerStore;

// A scratch file that removes itself.
struct TempFile {
    std::string path;

    explicit TempFile(const char* name)
    {
        path = std::string("test-store-") + name + ".txt";
        std::remove(path.c_str());
    }

    ~TempFile() { std::remove(path.c_str()); }
};

Session MakeSession(const std::string& ulid, const std::string& token)
{
    Session s;
    s.session_token     = token;
    s.player_ulid       = ulid;
    s.player_identifier = "pid-" + ulid;
    s.public_uid        = "PUB" + ulid;
    s.player_name       = "Name " + ulid;
    s.player_id         = 9007199254740993ULL;   // above 2^53
    s.player_created_at = 1767225600;            // 2026-01-01T00:00:00Z, UTC epoch seconds
    s.seen_before       = true;
    s.check_grant_notifications = true;
    return s;
}

// Wraps a writer in the resolver the store takes. The store resolves per call rather than
// capturing the handle, so a test that swaps the writer sees the swap - which is the point.
PlayerStore::WriterResolver Resolver(std::shared_ptr<IStateWriter> writer)
{
    return [writer]() -> std::shared_ptr<IStateWriter> { return writer; };
}

// --- the store -------------------------------------------------------------

void TestSaveAndFind()
{
    TempFile file("save");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid      = "ULID1";
    record.session          = MakeSession("ULID1", "tok-1");
    record.guest_identifier = "guest-1";
    store.Save(record);

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->session.has_value());
        CHECK_EQ(found->session->session_token, "tok-1");
        CHECK_EQ(found->guest_identifier, "guest-1");
    }

    CHECK(store.Find("nope") == nullptr);
}

// The whole point: a session survives a restart and comes back as the same player.
void TestSurvivesRestart()
{
    TempFile file("restart");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid      = "ULID1";
        record.session          = MakeSession("ULID1", "tok-1");
        record.guest_identifier = "guest-1";
        store.Save(record);
    }

    // A new store, as if the game restarted.
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    const std::vector<std::string> players = store.ListPlayers();
    CHECK_EQ_INT(static_cast<long long>(players.size()), 1);
    if (players.size() != 1) {
        return;
    }
    CHECK_EQ(players[0], "ULID1");

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found == nullptr) {
        return;
    }

    CHECK(found->session.has_value());
    if (found->session.has_value()) {
        CHECK_EQ(found->session->session_token, "tok-1");
        CHECK_EQ(found->session->player_identifier, "pid-ULID1");
        CHECK_EQ(found->session->public_uid, "PUBULID1");
        CHECK_EQ(found->session->player_name, "Name ULID1");
        CHECK(found->session->player_id == 9007199254740993ULL);   // exact, above 2^53
        CHECK(found->session->seen_before);
        CHECK(found->session->check_grant_notifications);
    }
    CHECK_EQ(found->guest_identifier, "guest-1");
}

// Two players do not overwrite each other, and both are listed.
void TestTwoPlayers()
{
    TempFile file("two");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    {
        PlayerStore store(Resolver(writer));

        PlayerRecord one;
        one.player_ulid = "ULID1";
        one.session     = MakeSession("ULID1", "tok-1");
        store.Save(one);

        PlayerRecord two;
        two.player_ulid = "ULID2";
        two.session     = MakeSession("ULID2", "tok-2");
        store.Save(two);
    }

    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(reopened));
    store.Restore();

    const std::vector<std::string> players = store.ListPlayers();
    CHECK_EQ_INT(static_cast<long long>(players.size()), 2);

    CHECK_EQ(store.SessionToken("ULID1"), "tok-1");
    CHECK_EQ(store.SessionToken("ULID2"), "tok-2");
}

// A writer that records the order of writes, so the metadata-first guarantee is observable.
//
// The in-memory `FileStateWriter` cannot show this: both writes happen inside one `Save`, so
// a test that only inspects the final state passes whichever order they were made in.
class RecordingWriter : public IStateWriter {
public:
    std::vector<std::string> writes;

    bool GetString(const std::string&, std::string&) override { return false; }
    void SetString(const std::string& key, const std::string&) override { writes.push_back(key); }

    bool GetInt64(const std::string&, std::int64_t&) override { return false; }
    void SetInt64(const std::string&, std::int64_t) override {}

    bool GetUInt64(const std::string&, std::uint64_t&) override { return false; }
    void SetUInt64(const std::string& key, std::uint64_t) override { writes.push_back(key); }

    bool GetDouble(const std::string&, double&) override { return false; }
    void SetDouble(const std::string&, double) override {}

    bool GetBool(const std::string&, bool&) override { return false; }
    void SetBool(const std::string& key, bool) override { writes.push_back(key); }

    void Erase(const std::string&) override {}
    bool Has(const std::string&) override { return false; }
};

// The metadata record is written before the per-player record, so a crash between the two
// leaves a discoverable player rather than an orphan.
void TestMetadataIsWrittenFirst()
{
    std::shared_ptr<RecordingWriter> writer = std::make_shared<RecordingWriter>();
    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid = "ULID1";
    record.session     = MakeSession("ULID1", "tok-1");
    store.Save(record);

    CHECK(!writer->writes.empty());
    if (writer->writes.empty()) {
        return;
    }

    // The very first write is the metadata record, before any per-player key.
    CHECK_EQ(writer->writes[0], "lootlocker_players");
}

// A player with an identity but no session is a real state: restored, not yet authenticated.
void TestIdentityWithoutSession()
{
    TempFile file("identity");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    {
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid      = "ULID1";
        record.guest_identifier = "guest-1";
        store.Save(record);
    }

    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(reopened));
    store.Restore();

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(!found->session.has_value());
        CHECK_EQ(found->guest_identifier, "guest-1");
    }
    CHECK_EQ(store.SessionToken("ULID1"), "");
}

// Ending a session keeps the identity, which is what guest continuity needs.
void TestClearSessionKeepsIdentity()
{
    TempFile file("clear");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid      = "ULID1";
    record.session          = MakeSession("ULID1", "tok-1");
    record.guest_identifier = "guest-1";
    store.Save(record);

    store.ClearSession("ULID1");

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(!found->session.has_value());
        CHECK_EQ(found->guest_identifier, "guest-1");
    }

    // And it survives a reload as "no session", not "a session with an empty token".
    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore reloaded(Resolver(reopened));
    reloaded.Restore();

    const PlayerRecord* after = reloaded.Find("ULID1");
    CHECK(after != nullptr);
    if (after != nullptr) {
        CHECK(!after->session.has_value());
        CHECK_EQ(after->guest_identifier, "guest-1");
    }
}

// A session with no ULID is stored under an empty key rather than dropped, and that key
// survives a restart.
//
// The metadata list is a JSON array precisely so an empty entry round-trips: a delimited
// string would have written an empty item and dropped it on read, so the session would be
// visible only until the game restarted.
void TestEmptyUlidSurvivesRestart()
{
    TempFile file("empty-ulid");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid = std::string();
        record.session     = MakeSession(std::string(), "tok-anon");
        store.Save(record);
    }

    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(reopened));
    store.Restore();

    const std::vector<std::string> players = store.ListPlayers();
    CHECK_EQ_INT(static_cast<long long>(players.size()), 1);
    if (players.size() != 1) {
        return;
    }
    CHECK(players[0].empty());

    const PlayerRecord* found = store.Find(std::string());
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->session.has_value());
        if (found->session.has_value()) {
            CHECK_EQ(found->session->session_token, "tok-anon");
        }
    }
    CHECK_EQ(store.SessionToken(std::string()), "tok-anon");
}

// The active player is the most recently saved or updated one, not the last in first-save
// order.
//
// Saving ULID1, then ULID2, then updating ULID1 leaves the order as `[ULID1, ULID2]`, so
// `back()` would still name ULID2 even though ULID1 is the player that was just
// authenticated.
void TestActivePlayerFollowsUpdates()
{
    TempFile file("active");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord first;
    first.player_ulid = "ULID1";
    first.session     = MakeSession("ULID1", "tok-1");
    store.Save(first);
    CHECK(store.ActivePlayer().has_value() && *store.ActivePlayer() == "ULID1");

    PlayerRecord second;
    second.player_ulid = "ULID2";
    second.session     = MakeSession("ULID2", "tok-2");
    store.Save(second);
    CHECK(store.ActivePlayer().has_value() && *store.ActivePlayer() == "ULID2");

    // Updating the first player makes it active again, without moving it in the order.
    first.session = MakeSession("ULID1", "tok-1b");
    store.Save(first);
    CHECK(store.ActivePlayer().has_value() && *store.ActivePlayer() == "ULID1");

    const std::vector<std::string> players = store.ListPlayers();
    CHECK_EQ_INT(static_cast<long long>(players.size()), 2);
    if (players.size() == 2) {
        CHECK_EQ(players[0], "ULID1");
        CHECK_EQ(players[1], "ULID2");
    }

    // And the active player survives a restart.
    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore reloaded(Resolver(reopened));
    reloaded.Restore();
    CHECK(reloaded.ActivePlayer().has_value() && *reloaded.ActivePlayer() == "ULID1");
}

// A replacement clears the fields the new record does not carry.
//
// **This is the test the first version was missing.** `Save` is documented as replacing a
// record, but when the replacement had no session it wrote none of the old session fields -
// so a prior `player_<ulid>_session_token` remained in the writer, and after a restart
// `LoadRecord` saw that stale token and resurrected the old session. The record is written
// whole, so a field absent from `record` is absent from the file.
void TestReplacementClearsStaleFields()
{
    TempFile file("replace");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord with_session;
    with_session.player_ulid      = "ULID1";
    with_session.session          = MakeSession("ULID1", "tok-1");
    with_session.guest_identifier = "guest-1";
    store.Save(with_session);

    // Replace it with an identity that has no session and no guest identifier.
    PlayerRecord identity_only;
    identity_only.player_ulid = "ULID1";
    store.Save(identity_only);

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(!found->session.has_value());
        CHECK(found->guest_identifier.empty());
    }

    // And the stale token is gone from the file, not merely from memory.
    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore reloaded(Resolver(reopened));
    reloaded.Restore();

    const PlayerRecord* after = reloaded.Find("ULID1");
    CHECK(after != nullptr);
    if (after != nullptr) {
        CHECK(!after->session.has_value());
        CHECK(after->guest_identifier.empty());
    }
    CHECK_EQ(reloaded.SessionToken("ULID1"), "");
}

void TestErase()
{
    TempFile file("erase");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid = "ULID1";
    record.session     = MakeSession("ULID1", "tok-1");
    store.Save(record);

    store.Erase("ULID1");

    CHECK(store.Find("ULID1") == nullptr);
    CHECK_EQ_INT(static_cast<long long>(store.ListPlayers().size()), 0);

    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore reloaded(Resolver(reopened));
    reloaded.Restore();
    CHECK(reloaded.Find("ULID1") == nullptr);
}

// The flat `guest_identifier` key is live state, not a legacy key to delete.
//
// An earlier version erased it on restore, which broke guest continuity outright: the next
// launch generated a new identifier and created a new account even though the session record
// had been restored. The key is what the next guest start reads, so it must survive.
void TestLegacyKeyIsKept()
{
    TempFile file("legacy");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        writer->SetString("lootlocker_guest_identifier", "staged-account");
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    CHECK(writer->Has("lootlocker_guest_identifier"));

    std::string staged;
    CHECK(writer->GetString("lootlocker_guest_identifier", staged));
    CHECK_EQ(staged, "staged-account");

    // And it is not a player: the metadata list is what says which records exist.
    CHECK_EQ_INT(static_cast<long long>(store.ListPlayers().size()), 0);
}

// `last_active_at` round-trips. A value that is written but never read back is worse than
// one that is not written at all, because it looks like it works.
void TestLastActiveAtRoundTrips()
{
    TempFile file("last-active");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid    = "ULID1";
        record.last_active_at = 1764849600;
        store.Save(record);
    }

    std::shared_ptr<FileStateWriter> reopened = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(reopened));
    store.Restore();

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK_EQ_INT(static_cast<long long>(found->last_active_at), 1764849600);
    }
}

// A present `session` that is not an object is a corrupt record, not an identity-only one.
//
// Treating it as "no session" would make a damaged cache look like a player who simply has
// not authenticated yet, and the caller would re-authenticate instead of surfacing the
// invalid cache.
void TestNonObjectSessionIsRejected()
{
    TempFile file("bad-session");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        writer->SetString("lootlocker_players", R"({"version":1,"players":["ULID1"]})");
        writer->SetString("lootlocker_player_ULID1",
                          R"({"version":1,"player_ulid":"ULID1","session":"not-an-object"})");
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    // Listed, because the metadata names it, but not loaded - the record is rejected.
    CHECK_EQ_INT(static_cast<long long>(store.ListPlayers().size()), 1);
    CHECK(store.Find("ULID1") == nullptr);
}

// `player_id` is required on `Session`, so a missing one is a malformed record rather than a
// session with id 0. Silently defaulting it would accept a corrupt cache and lose the real
// player identity.
void TestMissingPlayerIdIsRejected()
{
    TempFile file("no-player-id");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        writer->SetString("lootlocker_players", R"({"version":1,"players":["ULID1"]})");
        writer->SetString(
            "lootlocker_player_ULID1",
            R"({"version":1,"player_ulid":"ULID1","session":{"session_token":"tok-1"}})");
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    CHECK(store.Find("ULID1") == nullptr);
}

// Every SDK-owned key carries the prefix, so the SDK's state cannot collide with an adopter's
// own keys in the same writer.
void TestKeysArePrefixed()
{
    std::shared_ptr<RecordingWriter> writer = std::make_shared<RecordingWriter>();
    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid = "ULID1";
    record.session     = MakeSession("ULID1", "tok-1");
    store.Save(record);

    CHECK_EQ_INT(static_cast<long long>(writer->writes.size()), 2);
    if (writer->writes.size() == 2) {
        CHECK_EQ(writer->writes[0], "lootlocker_players");
        CHECK_EQ(writer->writes[1], "lootlocker_player_ULID1");
    }
}

// A null writer means the store works in memory and persists nothing.
void TestNullWriter(){
    std::shared_ptr<NullStateWriter> writer = std::make_shared<NullStateWriter>();
    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid = "ULID1";
    record.session     = MakeSession("ULID1", "tok-1");
    store.Save(record);

    // In memory it is there.
    CHECK(store.Find("ULID1") != nullptr);
    CHECK_EQ(store.SessionToken("ULID1"), "tok-1");

    // But a fresh store sees nothing.
    PlayerStore fresh(Resolver(writer));
    fresh.Restore();
    CHECK_EQ_INT(static_cast<long long>(fresh.ListPlayers().size()), 0);
}

// One write per player, not one per field.
//
// The flat-key layout made a separate `SetString` call per field, and `FileStateWriter`
// rewrites the whole file on every write - so saving one player was twelve full rewrites and
// a crash between any two left a half-written record.
void TestOneWritePerPlayer()
{
    std::shared_ptr<RecordingWriter> writer = std::make_shared<RecordingWriter>();
    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid      = "ULID1";
    record.session          = MakeSession("ULID1", "tok-1");
    record.guest_identifier = "guest-1";
    store.Save(record);

    // Two writes: the metadata record, then the player record. Not twelve.
    CHECK_EQ_INT(static_cast<long long>(writer->writes.size()), 2);
    if (writer->writes.size() == 2) {
        CHECK_EQ(writer->writes[0], "lootlocker_players");
        CHECK_EQ(writer->writes[1], "lootlocker_player_ULID1");
    }
}

// The record carries a format version, so a future layout change can be migrated rather than
// guessed at.
void TestRecordCarriesVersion()
{
    TempFile file("version");
    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    PlayerStore store(Resolver(writer));

    PlayerRecord record;
    record.player_ulid = "ULID1";
    record.session     = MakeSession("ULID1", "tok-1");
    store.Save(record);

    std::string text;
    CHECK(writer->GetString("lootlocker_player_ULID1", text));
    CHECK(text.find("\"version\":1") != std::string::npos);
}

// A record holding the old string form is still read.
//
// **Not a version migration** (owner, 2026-12-08): the SDK has no users, so there is no cache
// in the wild and no version bump. But a developer's own machine may hold a record from before
// `player_created_at` became epoch seconds, and losing it would be a confusing way to start
// the day. The decoder accepts both forms; that is a courtesy, not a compatibility promise.
void TestLegacyStringTimestampIsRead()
{
    TempFile file("v1-migrate");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        writer->SetString("lootlocker_players", R"({"version":1,"players":["ULID1"]})");
        writer->SetString(
            "lootlocker_player_ULID1",
            R"({"version":1,"player_ulid":"ULID1","session":{"session_token":"tok-1",)"
            R"("player_id":1,"player_created_at":"2026-01-01T00:00:00Z"}})");
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    const PlayerRecord* found = store.Find("ULID1");
    CHECK(found != nullptr);
    if (found == nullptr) {
        return;
    }

    CHECK(found->session.has_value());
    if (found->session.has_value()) {
        // The string was parsed to epoch seconds rather than dropped.
        CHECK_EQ_INT(static_cast<long long>(found->session->player_created_at), 1767225600);
    }
}

// A record from a future version is skipped rather than half-loaded.
void TestUnknownVersionIsSkipped()
{
    TempFile file("future");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        writer->SetString("lootlocker_players", R"({"version":1,"players":["ULID1"]})");
        writer->SetString("lootlocker_player_ULID1", R"({"version":99,"player_ulid":"ULID1"})");
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    PlayerStore store(Resolver(writer));
    store.Restore();

    // Listed, because the metadata names it, but not loaded.
    CHECK_EQ_INT(static_cast<long long>(store.ListPlayers().size()), 1);
    CHECK(store.Find("ULID1") == nullptr);
}

// --- the client surface ----------------------------------------------------

Config MakeConfig()
{
    Config config;
    config.domain_key   = "testdomain";
    config.game_api_key     = "testgamekey";
    config.game_version = "1.0.0";
    return config;
}

void TestClientRestore()
{
    TempFile file("client");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid = "ULID1";
        record.session     = MakeSession("ULID1", "tok-1");
        store.Save(record);
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    Client client(config);

    // **Restoring is per-player now**, so the metadata list is read first and then one
    // player is restored by ULID.
    const lootlocker::Optional<lootlocker::Player> restored = client.RestoreSession("ULID1");
    CHECK(restored.has_value());

    const std::vector<std::string> players = client.ListCachedPlayers();
    CHECK_EQ_INT(static_cast<long long>(players.size()), 1);

    const lootlocker::Optional<Session> session = client.GetCachedSession("ULID1");
    CHECK(session.has_value());
    if (session.has_value()) {
        CHECK_EQ(session->session_token, "tok-1");
    }

    CHECK_EQ(client.GetSessionToken("ULID1"), "tok-1");
    CHECK_EQ(client.GetSessionToken("nope"), "");

    // An unknown ULID is the one failure, and it is `Optional` empty rather than an error.
    CHECK(!client.RestoreSession("nope").has_value());
}

// Restoring is explicit: constructing a client must not read the file (D9).
void TestRestoreIsExplicit()
{
    TempFile file("explicit");

    {
        std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
        PlayerStore store(Resolver(writer));

        PlayerRecord record;
        record.player_ulid = "ULID1";
        record.session     = MakeSession("ULID1", "tok-1");
        store.Save(record);
    }

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    Client client(config);

    // Not restored yet.
    CHECK_EQ_INT(static_cast<long long>(client.ListCachedPlayers().size()), 0);

    const lootlocker::Optional<lootlocker::Player> restored = client.RestoreSession("ULID1");
    CHECK(restored.has_value());
    CHECK_EQ_INT(static_cast<long long>(client.ListCachedPlayers().size()), 1);
}

} // namespace

int main()
{
    TestSaveAndFind();
    TestSurvivesRestart();
    TestTwoPlayers();
    TestMetadataIsWrittenFirst();
    TestOneWritePerPlayer();
    TestRecordCarriesVersion();
    TestLegacyStringTimestampIsRead();
    TestUnknownVersionIsSkipped();
    TestIdentityWithoutSession();
    TestClearSessionKeepsIdentity();
    TestEmptyUlidSurvivesRestart();
    TestActivePlayerFollowsUpdates();
    TestReplacementClearsStaleFields();
    TestErase();
    TestLegacyKeyIsKept();
    TestLastActiveAtRoundTrips();
    TestNonObjectSessionIsRejected();
    TestMissingPlayerIdIsRejected();
    TestKeysArePrefixed();
    TestNullWriter();
    TestClientRestore();
    TestRestoreIsExplicit();
    return testing::Report();
}
