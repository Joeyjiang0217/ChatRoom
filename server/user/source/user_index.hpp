#pragma once
// The Elasticsearch mapping for the user index, in ONE place: the server
// creates it at startup, the service re-checks it after an indexing failure,
// and the tests build their own to run against. Three copies would eventually
// differ in exactly the field that makes a query behave differently in tests
// than in production.
//
// Declared explicitly rather than left to dynamic mapping, because ES creates
// an index on the first document written and guesses every type -- and the
// guess cannot be corrected afterwards without reindexing. Its guess for a
// string is `text`, i.e. tokenised, so a filter on user_id would match on
// fragments of other ids.
//
// ⚠️ The reference's equivalent never took effect at all: it calls
// elasticlient's `index()`, which writes a DOCUMENT, so its settings and
// mappings were stored as a document body under the id "default_index_id" and
// the real mapping was ES's guess all along. Its search then works by accident,
// because dynamic mapping happens to create the `.keyword` sub-fields its
// queries use -- which also means fixing the bug would break the search.
#include <memory>
#include <string>

#include "es.hpp"

namespace chat_im {

inline bool ensureUserIndex(const std::shared_ptr<elasticlient::Client> &es,
                            const std::string &index) {
    return ESIndex(es, index)
        // Matched whole or not at all: this is an identifier, and it is also
        // what excludes the caller from their own search results.
        .append("user_id",  "keyword", "standard", true)
        // The reason this index exists. Analyzed with ik, which is what makes a
        // Chinese nickname findable by a fragment of itself.
        .append("nickname", "text",    "ik_max_word", true)
        // Exact match only -- searching for part of a phone number is not a
        // feature, it is an enumeration tool.
        .append("phone",    "keyword", "standard", true)
        .append("description", "text", "ik_max_word", true)
        // Stored so a search hit can render an avatar without a second lookup,
        // but not searchable: nobody searches for a file id.
        //
        // ⚠️ `index: false`, which is what `searchable=false` emits here -- NOT
        // `enabled: false`. `enabled` is only accepted on object fields and on
        // _source; on a keyword ES rejects the entire mapping.
        .append("avatar_id", "keyword", "standard", false)
        // ★ `username` is deliberately absent. It is a credential, and a
        // searchable list of login names is a gift to credential stuffing.
        .create();
}

}  // namespace chat_im
