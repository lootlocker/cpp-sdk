#pragma once

// The broadcasts endpoint definition (T17). Internal: `src/` is not on an adopter's include
// path (D18).
//
// **The definition lives in `lootlocker::core` but in the broadcasts module's directory.**
// That is not a contradiction: `core` the *namespace* is where definitions belong (D27), and
// `core` the *target* must not depend on a feature module (D17). Putting the definition in
// `src/core/` would make the core library reference a module type, which is the coupling the
// module boundary exists to prevent.
//
// It is a header rather than a file-local type because two translation units need it: the
// module's own (`broadcasts.cpp`, which decodes the response) and the facade's
// (`broadcasts_facade.cpp`, which sends the request). The facade is split out so an
// auth-only adopter does not link this module at all (D29).

#include <lootlocker/broadcasts.h>
#include <lootlocker/header_map.h>
#include <lootlocker/json_value.h>
#include <lootlocker/result.h>

// `RawResponse`, which `NormalizeResponse` takes. It is the definition layer's own type, so
// a definition that has a `NormalizeResponse` hook has to see it.
#include "core/definition.h"
#include "core/query_parameters.h"

#include <map>
#include <string>
#include <vector>

namespace lootlocker {
namespace core {

struct ListBroadcastsRequest {
    int         limit = 1;
    std::string accept_language;
};

struct ListBroadcastsResponse {
    std::vector<Broadcast> broadcasts;
};

// Lifts the reserved localisation keys into the named fields.
//
// **The keys stay in `extra`.** The Unreal SDK removes them, which makes the ergonomic path
// lossy: an adopter who wants the raw map has to choose between it and the named fields.
// Here the named fields are a convenience over the map, not a replacement for it.
//
// A missing reserved key leaves its field empty rather than failing the decode. A broadcast
// may legitimately carry only a headline, and the backend writes all five keys on insert -
// so an absent one means the row predates a key, not that the response is malformed.
inline void LiftReservedKeys(Broadcast& broadcast)
{
    for (BroadcastLocalization& language : broadcast.languages) {
        const auto lift = [&language](const char* key, std::string& field) {
            const std::map<std::string, std::string>::const_iterator it =
                language.extra.find(key);
            if (it != language.extra.end()) {
                field = it->second;
            }
        };

        lift("ll.headline", language.headline);
        lift("ll.body", language.body);
        lift("ll.image_url", language.image_url);
        lift("ll.action", language.action);
        lift("ll.action_name", language.action_name);
    }
}

struct ListBroadcastsDef {
    static constexpr const char* kMethod = "GET";
    static constexpr const char* kPath   = "/game/broadcasts/v1";

    // The response carries a required `broadcasts` field, so an empty body is a malformed
    // response rather than "no broadcasts". Without this a 200 with no body would report
    // success with an empty list, which is indistinguishable from a player who genuinely has
    // none - and the caller would have no way to tell a broken server from a quiet one.
    static constexpr bool kAllowEmptyResponse = false;

    // `kRequiresSession` is left at its default of true. The endpoint is mounted behind
    // `gameauth.Middleware`, so a tokenless request is rejected before the handler runs -
    // and the handler reads the player, platform, timezone and last-seen off the session's
    // claims, so there is nothing to answer without one.

    using Request  = ListBroadcastsRequest;
    using Response = ListBroadcastsResponse;

    static void ConstructQueryParameters(const Request& r, QueryParameters& out)
    {
        // Required by the API. The backend clamps a non-positive value to 10 and anything
        // above 100 to 100, so the SDK sends what the caller asked for rather than guessing.
        out.Add("limit", r.limit);
    }

    static void ConstructHeaders(const Request& r, HeaderMap& out)
    {
        // Omitted when empty, so "let the server decide" is visible on the wire rather than
        // being sent as an empty header the backend would have to special-case.
        if (!r.accept_language.empty()) {
            out.Set("Accept-Language", r.accept_language);
        }
    }

    static void NormalizeResponse(Response& r, const RawResponse&)
    {
        for (Broadcast& broadcast : r.broadcasts) {
            LiftReservedKeys(broadcast);
        }
    }
};

// Declared here and defined in `broadcasts.cpp`, so the two translation units that include
// this header do not each emit a definition.
Result<Empty> from_json(const JsonValue& j, ListBroadcastsResponse& out);

} // namespace core
} // namespace lootlocker
