#include "player_store.h"

#include <algorithm>
#include <map>
#include <utility>

namespace lootlocker {
namespace core {

namespace {

// The metadata record: the saved ULIDs, in order.
//
// A single key holding a comma-separated list, because `IStateWriter` has no list type and
// adding one would change the seam for every adopter.
//
// **Comma, not newline.** `FileStateWriter` sanitises newlines to spaces (a value must not
// break the line-based file format), so a newline-separated list would silently flatten into
// one unparseable entry. A ULID is Crockford base32 - `0-9` and `A-Z` minus `I`, `L`, `O`,
// `U` - so a comma cannot appear in one.
const char* const kMetadataKey = "players";

// Per-player keys. Prefixed so a player's data cannot collide with the metadata record or
// with anything an adopter stores in the same writer.
const char* const kSessionTokenKey      = "session_token";
const char* const kPlayerIdentifierKey  = "player_identifier";
const char* const kPlayerUlidKey        = "player_ulid";
const char* const kPublicUidKey         = "public_uid";
const char* const kPlayerNameKey        = "player_name";
const char* const kPlayerIdKey          = "player_id";
const char* const kPlayerCreatedAtKey   = "player_created_at";
const char* const kSeenBeforeKey        = "seen_before";
const char* const kCheckGrantsKey       = "check_grant_notifications";
const char* const kGuestIdentifierKey   = "guest_identifier";
const char* const kWhiteLabelEmailKey   = "white_label_email";
const char* const kWhiteLabelTokenKey   = "white_label_token";

// The legacy flat key from before D29. Ignored and deleted rather than honoured: a stale
// file would otherwise resurrect a dead account.
const char* const kLegacyGuestIdentifierKey = "guest_identifier";

std::string PlayerKey(const std::string& ulid, const char* field)
{
    return "player_" + ulid + "_" + field;
}

std::vector<std::string> SplitList(const std::string& text)
{
    std::vector<std::string> out;
    std::string current;
    for (const char c : text) {
        if (c == ',') {
            if (!current.empty()) {
                out.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        out.push_back(current);
    }
    return out;
}

std::string JoinList(const std::vector<std::string>& items)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out += items[i];
    }
    return out;
}

} // namespace

struct PlayerStore::Impl {
    std::weak_ptr<IStateWriter> writer;

    // Insertion-ordered, because `ListPlayers` promises the order they were first saved and
    // a `std::map` would reorder them.
    std::vector<std::string>          order;
    std::map<std::string, PlayerRecord> records;

    bool restored = false;

    std::shared_ptr<IStateWriter> Writer() const { return writer.lock(); }

    void WriteMetadata()
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }
        w->SetString(kMetadataKey, JoinList(order));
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

        for (const std::string& ulid : SplitList(text)) {
            if (std::find(order.begin(), order.end(), ulid) == order.end()) {
                order.push_back(ulid);
            }
        }
    }

    void LoadRecord(const std::string& ulid)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        PlayerRecord record;
        record.player_ulid = ulid;

        std::string value;
        if (w->GetString(PlayerKey(ulid, kGuestIdentifierKey), value)) {
            record.guest_identifier = value;
        }
        if (w->GetString(PlayerKey(ulid, kWhiteLabelEmailKey), value)) {
            record.white_label_email = value;
        }
        if (w->GetString(PlayerKey(ulid, kWhiteLabelTokenKey), value)) {
            record.white_label_token = value;
        }

        // The session is present only when a token was saved. A player with an identity but
        // no token is a restored-but-not-authenticated player, which is a real state.
        std::string token;
        if (w->GetString(PlayerKey(ulid, kSessionTokenKey), token) && !token.empty()) {
            Session session;
            session.session_token = token;

            if (w->GetString(PlayerKey(ulid, kPlayerIdentifierKey), value)) {
                session.player_identifier = value;
            }
            if (w->GetString(PlayerKey(ulid, kPlayerUlidKey), value)) {
                session.player_ulid = value;
            }
            if (w->GetString(PlayerKey(ulid, kPublicUidKey), value)) {
                session.public_uid = value;
            }
            if (w->GetString(PlayerKey(ulid, kPlayerNameKey), value)) {
                session.player_name = value;
            }
            if (w->GetString(PlayerKey(ulid, kPlayerCreatedAtKey), value)) {
                session.player_created_at = value;
            }

            std::uint64_t player_id = 0;
            if (w->GetUInt64(PlayerKey(ulid, kPlayerIdKey), player_id)) {
                session.player_id = player_id;
            }

            bool flag = false;
            if (w->GetBool(PlayerKey(ulid, kSeenBeforeKey), flag)) {
                session.seen_before = flag;
            }
            if (w->GetBool(PlayerKey(ulid, kCheckGrantsKey), flag)) {
                session.check_grant_notifications = flag;
            }

            record.session = session;
        }

        records[ulid] = record;
    }

    void WriteRecord(const PlayerRecord& record)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        const std::string& ulid = record.player_ulid;

        if (!record.guest_identifier.empty()) {
            w->SetString(PlayerKey(ulid, kGuestIdentifierKey), record.guest_identifier);
        }
        if (!record.white_label_email.empty()) {
            w->SetString(PlayerKey(ulid, kWhiteLabelEmailKey), record.white_label_email);
        }
        if (!record.white_label_token.empty()) {
            w->SetString(PlayerKey(ulid, kWhiteLabelTokenKey), record.white_label_token);
        }

        if (record.session.has_value()) {
            const Session& s = *record.session;
            w->SetString(PlayerKey(ulid, kSessionTokenKey), s.session_token);
            w->SetString(PlayerKey(ulid, kPlayerIdentifierKey), s.player_identifier);
            w->SetString(PlayerKey(ulid, kPlayerUlidKey), s.player_ulid);
            w->SetString(PlayerKey(ulid, kPublicUidKey), s.public_uid);
            w->SetString(PlayerKey(ulid, kPlayerNameKey), s.player_name);
            w->SetString(PlayerKey(ulid, kPlayerCreatedAtKey), s.player_created_at);
            w->SetUInt64(PlayerKey(ulid, kPlayerIdKey), s.player_id);
            w->SetBool(PlayerKey(ulid, kSeenBeforeKey), s.seen_before);
            w->SetBool(PlayerKey(ulid, kCheckGrantsKey), s.check_grant_notifications);
        }
    }

    void EraseRecord(const std::string& ulid)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        const char* const fields[] = {
            kSessionTokenKey, kPlayerIdentifierKey, kPlayerUlidKey, kPublicUidKey,
            kPlayerNameKey,   kPlayerIdKey,         kPlayerCreatedAtKey, kSeenBeforeKey,
            kCheckGrantsKey,  kGuestIdentifierKey,  kWhiteLabelEmailKey, kWhiteLabelTokenKey,
        };
        for (const char* field : fields) {
            w->Erase(PlayerKey(ulid, field));
        }
    }
};

PlayerStore::PlayerStore(std::weak_ptr<IStateWriter> writer) : m_impl(new Impl())
{
    m_impl->writer = std::move(writer);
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

    // The legacy flat key is deleted rather than honoured. There are no users yet, so there
    // is no migration to write - but a stale file must not resurrect a dead account.
    if (std::shared_ptr<IStateWriter> w = m_impl->Writer()) {
        w->Erase(kLegacyGuestIdentifierKey);
    }
}

std::vector<std::string> PlayerStore::ListPlayers() const
{
    return m_impl->order;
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
        // The metadata record goes first, so a crash between the two leaves a discoverable
        // player with no data rather than data with no discoverable player.
        m_impl->WriteMetadata();
    }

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

    // The token is erased rather than blanked, so a later `LoadRecord` sees "no session"
    // rather than "a session with an empty token".
    if (std::shared_ptr<IStateWriter> w = m_impl->Writer()) {
        w->Erase(PlayerKey(player_ulid, kSessionTokenKey));
    }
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

    m_impl->EraseRecord(player_ulid);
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
