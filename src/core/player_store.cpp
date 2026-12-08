#include "player_store.h"

#include <lootlocker/json_builder.h>
#include <lootlocker/json_value.h>
#include <lootlocker/timezone.h>

#include "json.h"

#include <algorithm>
#include <map>
#include <utility>

namespace lootlocker {
namespace core {

// The prefix every SDK-owned key carries, **without a trailing separator**. The separator is
// added where the key is built, so the prefix and the separator are two decisions rather than
// one string that has to be read carefully to see where it ends.
const char* const kKeyPrefix = "lootlocker";

namespace {

// The separator between the prefix and the key's own name.
const char* const kKeySeparator = "_";

// The per-player key's own prefix, before the ULID.
const char* const kPlayerKeyPrefix = "player_";

// The metadata record's own name.
const char* const kMetadataKeyName = "players";

// The guest identifier's own name.
const char* const kGuestIdentifierKeyName = "guest_identifier";

// Builds a prefixed key from its own name.
std::string PrefixedKey(const std::string& name)
{
    return std::string(kKeyPrefix) + kKeySeparator + name;
}

// The metadata record: the saved ULIDs, in order, plus a format version.
//
// **One key holding one JSON document**, not a delimited string. A delimiter has to be
// chosen to be impossible in the values, and `FileStateWriter` sanitises newlines - which is
// how the first attempt at this silently flattened two players into one entry.
const std::string kMetadataKey = PrefixedKey(kMetadataKeyName);

// The format version. Present so a future layout change can be migrated rather than guessed
// at; the flat-key layout had nowhere to record one, which is why the legacy key had to be
// deleted and hoped about.
//
// **Still 1, deliberately** (owner, 2026-12-08). `player_created_at` changed from an RFC3339
// string to epoch seconds, which would normally be a version bump - but the SDK has no users
// and is in internal development only, so there is no cache in the wild to migrate. Bumping
// would mean writing a migration path for a format nobody has ever written.
//
// The decoder still accepts a string, because a developer's own machine may hold a record
// from before the change and losing it would be a confusing way to start the day. That is a
// courtesy, not a compatibility promise: when the SDK ships, this becomes a real version.
constexpr int kFormatVersion = 1;

// One key per player, holding that player's record as a JSON document.
//
// **One write per player, not twelve.** The flat-key layout made a separate `SetString` call
// per field, and `FileStateWriter` rewrites the whole file on every write - so saving one
// player was twelve full rewrites and a crash between any two left a half-written record.
std::string PlayerKey(const std::string& ulid)
{
    return PrefixedKey(std::string(kPlayerKeyPrefix) + ulid);
}

} // namespace

// **The value already carries the prefix**, so every caller - auth, the client and the store -
// gets the same key without having to remember to apply it. A key that is prefixed at some
// call sites and not others is worse than no prefix at all: it silently splits the state in
// two.
const std::string kGuestIdentifierKey = PrefixedKey(kGuestIdentifierKeyName);

} // namespace core

// In `lootlocker`, not `lootlocker::core`, because `session.h` declares it there and
// `JsonBuilder::Set` finds it by ADL.
void to_json(JsonBuilder& b, const Session& s)
{
    b.Set("session_token", s.session_token);
    b.Set("player_identifier", s.player_identifier);
    b.Set("player_ulid", s.player_ulid);
    b.Set("public_uid", s.public_uid);
    b.Set("player_name", s.player_name);
    b.Set("player_id", s.player_id);
    b.Set("player_created_at", s.player_created_at);
    b.Set("refresh_token", s.refresh_token);
    b.Set("seen_before", s.seen_before);
    b.Set("check_grant_notifications", s.check_grant_notifications);
}

namespace core {
namespace {

// The record as one document. `version` is written so a future reader can tell what it is
// looking at.
void to_json(JsonBuilder& b, const PlayerRecord& r)
{
    b.Set("version", kFormatVersion);
    b.Set("player_ulid", r.player_ulid);
    b.Set("guest_identifier", r.guest_identifier);
    b.Set("white_label_email", r.white_label_email);
    b.Set("white_label_token", r.white_label_token);

    // Server time, from the response's `Date` header. Persisted because it is what orders
    // cached players by last activity across a restart - a value that is written but never
    // read back is worse than one that is not written at all, because it looks like it works.
    b.Set("last_active_at", r.last_active_at);


    if (r.session.has_value()) {
        b.Set("session", *r.session);
    }
}

// Reads a record back. Returns false when the document is not a record this version
// understands, so a corrupt or future-version entry is skipped rather than half-loaded.
bool FromJson(const JsonValue& j, PlayerRecord& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        return false;
    }

    const JsonValue version = j["version"];
    if (!version.IsInteger() || version.AsInt64() != kFormatVersion) {
        return false;
    }

    Error error;
    if (!ReadRequiredString(j, "player_ulid", out.player_ulid, error)) {
        return false;
    }
    if (!ReadOptionalString(j, "guest_identifier", out.guest_identifier, error) ||
        !ReadOptionalString(j, "white_label_email", out.white_label_email, error) ||
        !ReadOptionalString(j, "white_label_token", out.white_label_token, error)) {
        return false;
    }

    // Optional, because a record written before this field existed has none. A present value
    // of the wrong type is a corrupt record rather than an absent one, so it fails.
    //
    // `Invalid` is what `operator[]` returns for a missing key, and `Null` is an explicit
    // JSON null; both mean "not present" here.
    const JsonValue last_active = j["last_active_at"];
    if (last_active.GetKind() != JsonValue::Kind::Invalid &&
        last_active.GetKind() != JsonValue::Kind::Null) {
        if (!last_active.IsInteger()) {
            return false;
        }
        out.last_active_at = last_active.AsInt64();
    }

    // **A present `session` that is not an object is a corrupt record, not an identity-only
    // one.** Treating it as "no session" would make a damaged cache look like a player who
    // simply has not authenticated yet, and the caller would re-authenticate instead of
    // surfacing the invalid cache. An *absent* field is the legitimate identity-only case.
    const JsonValue session = j["session"];
    if (session.GetKind() != JsonValue::Kind::Invalid &&
        session.GetKind() != JsonValue::Kind::Null) {
        if (session.GetKind() != JsonValue::Kind::Object) {
            return false;
        }

        Session s;
        if (!ReadRequiredString(session, "session_token", s.session_token, error) ||
            !ReadOptionalString(session, "player_identifier", s.player_identifier, error) ||
            !ReadOptionalString(session, "player_ulid", s.player_ulid, error) ||
            !ReadOptionalString(session, "public_uid", s.public_uid, error) ||
            !ReadOptionalString(session, "player_name", s.player_name, error) ||
            !ReadOptionalString(session, "refresh_token", s.refresh_token, error) ||
            !ReadOptionalBool(session, "seen_before", s.seen_before, error) ||
            !ReadOptionalBool(session, "check_grant_notifications",
                              s.check_grant_notifications, error)) {
            return false;
        }

        // **A number, but a string is still accepted.** This is the record decoder, not the
        // wire decoder: the record is the SDK's own format and stores epoch seconds directly.
        // A record written before the change holds the wire string, and a developer's own
        // machine may still have one - losing it would be a confusing way to start the day.
        // That is a courtesy, not a compatibility promise: the SDK has no users yet.
        //
        // Optional, because a record written before this field existed has none. A present
        // value of the wrong type is a corrupt record rather than an absent one, so it fails.
        const JsonValue created_at = session["player_created_at"];
        if (created_at.GetKind() != JsonValue::Kind::Invalid &&
            created_at.GetKind() != JsonValue::Kind::Null) {
            if (created_at.IsInteger()) {
                s.player_created_at = created_at.AsInt64();
            } else if (created_at.GetKind() == JsonValue::Kind::String) {
                std::int64_t migrated = 0;
                if (!TryParseRfc3339(created_at.AsString(), migrated)) {
                    return false;
                }
                s.player_created_at = migrated;
            } else {
                return false;
            }
        }

        // **Required, not "assign when it happens to be unsigned".** `player_id` is required
        // on `Session` (see `session.h`), so a missing, signed or wrong-typed value is a
        // malformed record rather than a session with id 0. Silently defaulting it would
        // accept a corrupt cache and lose the real player identity.
        if (!ReadRequiredUInt64(session, "player_id", s.player_id, error)) {
            return false;
        }

        out.session = s;
    }

    return true;
}

} // namespace

struct PlayerStore::Impl {
    WriterResolver resolve_writer;

    // Insertion-ordered, because `ListPlayers` promises the order they were first saved and
    // a `std::map` would reorder them.
    std::vector<std::string>            order;
    std::map<std::string, PlayerRecord> records;

    // The most recently saved or updated player. Separate from `order`, which is first-save
    // order and so does not move when an existing player is updated.
    //
    // `Optional` because an empty ULID is a legal key: "no active player" and "the active
    // player is the one with no ULID" are different states, and a bare string cannot tell
    // them apart.
    Optional<std::string> active;

    bool restored = false;

    std::shared_ptr<IStateWriter> Writer() const
    {
        return resolve_writer ? resolve_writer() : std::shared_ptr<IStateWriter>();
    }

    void WriteMetadata()
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        JsonBuilder b;
        b.Set("version", kFormatVersion);
        b.SetStringArray("players", order);
        // The active player is persisted alongside the list, because it is not derivable from
        // it: the list is first-save order, so the most recently updated player is not
        // necessarily the last entry.
        if (active.has_value()) {
            b.Set("active", *active);
        }
        w->SetString(kMetadataKey, b.ToJson());
    }
    void ReadMetadata()
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        std::string text;
        if (!w->GetString(kMetadataKey, text)) {
            return;
        }

        Result<JsonValue> parsed = ParseJson(text);
        if (!parsed.Ok()) {
            return;
        }

        const JsonValue root = parsed.Value();
        if (root.GetKind() != JsonValue::Kind::Object) {
            return;
        }

        const JsonValue version = root["version"];
        if (!version.IsInteger() || version.AsInt64() != kFormatVersion) {
            return;
        }

        const JsonValue players = root["players"];
        if (players.GetKind() == JsonValue::Kind::Array) {
            for (std::size_t i = 0; i < players.Size(); ++i) {
                const JsonValue item = players.At(i);
                if (item.GetKind() != JsonValue::Kind::String) {
                    continue;
                }
                const std::string ulid = item.AsString();
                if (std::find(order.begin(), order.end(), ulid) == order.end()) {
                    order.push_back(ulid);
                }
            }
        }

        // The active player, when the record names one the list also names. A record that
        // names an unknown player is ignored rather than trusted: the list is what says which
        // records exist, so an active entry outside it would point at nothing.
        const JsonValue active_value = root["active"];
        if (active_value.GetKind() == JsonValue::Kind::String) {
            const std::string named = active_value.AsString();
            if (std::find(order.begin(), order.end(), named) != order.end()) {
                active = named;
            }
        }
    }

    void LoadRecord(const std::string& ulid)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        std::string text;
        if (!w->GetString(PlayerKey(ulid), text)) {
            return;
        }

        Result<JsonValue> parsed = ParseJson(text);
        if (!parsed.Ok()) {
            return;
        }

        PlayerRecord record;
        if (!FromJson(parsed.Value(), record)) {
            return;
        }

        // The key is authoritative for which player this is, so a record whose own ULID
        // disagrees is still filed under its key rather than silently moving.
        record.player_ulid = ulid;
        records[ulid] = record;
    }

    void WriteRecord(const PlayerRecord& record)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        JsonBuilder b;
        to_json(b, record);
        w->SetString(PlayerKey(record.player_ulid), b.ToJson());
    }
};

PlayerStore::PlayerStore(WriterResolver resolve_writer) : m_impl(new Impl())
{
    m_impl->resolve_writer = std::move(resolve_writer);
}

PlayerStore::~PlayerStore() = default;

void PlayerStore::Restore()
{
    if (m_impl->restored) {
        return;
    }
    m_impl->restored = true;

    m_impl->ReadMetadata();

    for (const std::string& ulid : m_impl->order) {
        m_impl->LoadRecord(ulid);
    }

    // **The flat `guest_identifier` key is NOT deleted.** It is the staging value the next
    // guest start reads, written before the request is sent because the ULID is not known
    // until the response arrives. Erasing it here broke guest continuity outright: the next
    // launch generated a new identifier and created a new account even though the session
    // record had been restored. `Client::SetSession` copies it into the player's record, so
    // the two agree for the active guest and neither is redundant.
}

std::vector<std::string> PlayerStore::ListPlayers() const
{
    return m_impl->order;
}

Optional<std::string> PlayerStore::ActivePlayer() const
{
    return m_impl->active;
}

const PlayerRecord* PlayerStore::Find(const std::string& player_ulid) const
{
    const std::map<std::string, PlayerRecord>::const_iterator it =
        m_impl->records.find(player_ulid);
    return it == m_impl->records.end() ? nullptr : &it->second;
}

void PlayerStore::Save(const PlayerRecord& record)
{
    // An empty ULID is a legal key: `Client::SetSession` stores a session that has no ULID
    // under one, rather than silently dropping it. A real player's ULID is never empty, so
    // there is no collision.
    const bool is_new =
        std::find(m_impl->order.begin(), m_impl->order.end(), record.player_ulid) ==
        m_impl->order.end();

    if (is_new) {
        m_impl->order.push_back(record.player_ulid);
    }

    // The most recently saved player is the active one, whether it was new or an update.
    // Tracked separately from `order`, which is first-save order and so does not move when an
    // existing player is updated.
    m_impl->active = record.player_ulid;
    // The metadata record goes first, so a crash between the two leaves a discoverable player
    // with no data rather than data with no discoverable player. It is written once, after
    // both the order and the active player are updated, so the two cannot disagree on disk.
    m_impl->WriteMetadata();

    m_impl->records[record.player_ulid] = record;
    m_impl->WriteRecord(record);
}

void PlayerStore::ClearSession(const std::string& player_ulid)
{
    const std::map<std::string, PlayerRecord>::iterator it = m_impl->records.find(player_ulid);
    if (it == m_impl->records.end()) {
        return;
    }

    it->second.session.reset();

    // The whole record is rewritten without the session, so the file never holds a session
    // with an empty token.
    m_impl->WriteRecord(it->second);
}

void PlayerStore::Erase(const std::string& player_ulid)
{
    m_impl->records.erase(player_ulid);

    const std::vector<std::string>::iterator it =
        std::find(m_impl->order.begin(), m_impl->order.end(), player_ulid);
    if (it != m_impl->order.end()) {
        m_impl->order.erase(it);
        m_impl->WriteMetadata();
    }

    if (std::shared_ptr<IStateWriter> w = m_impl->Writer()) {
        w->Erase(PlayerKey(player_ulid));
    }
}

std::string PlayerStore::SessionToken(const std::string& player_ulid) const
{
    const PlayerRecord* record = Find(player_ulid);
    if (record == nullptr || !record->session.has_value()) {
        return std::string();
    }
    return record->session->session_token;
}

} // namespace core
} // namespace lootlocker
