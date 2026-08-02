#pragma once
// The Elasticsearch mapping for the message index, in ONE place.
//
// Three callers need it and must not drift: the server creates the index at
// startup, the service re-checks it after an indexing failure, and the tests
// build their own index to run against. A mapping duplicated across those three
// would eventually differ in exactly the field that makes a query behave
// differently in tests than in production.
//
// Why it is declared at all, rather than left to dynamic mapping: ES creates an
// index automatically on the first document written to it, guessing every type.
// Its guess for a string is `text`, i.e. tokenised -- so chat_session_id would
// be split into terms and a filter on one session could match another's. The
// guess also cannot be corrected later: changing a field's type requires
// reindexing into a new index. Creating it explicitly, before anything is
// written, is the only moment this is cheap.
#include <memory>
#include <string>
#include "es.hpp"

namespace chat_im {

inline bool ensureMessageIndex(const std::shared_ptr<elasticlient::Client> &es,
                               const std::string &index) {
    return ESIndex(es, index)
        // Ids: matched whole or not at all. `standard` is passed only because
        // the parameter exists -- keyword fields are never analyzed, and the
        // builder drops the analyzer for anything that is not `text`.
        .append("message_id",      "keyword", "standard", true)
        .append("chat_session_id", "keyword", "standard", true)
        .append("user_id",         "keyword", "standard", true)
        // Sorting key. Stored as an epoch `long`, not a date: the same
        // representation as the MySQL column, so the two cannot disagree about
        // a timezone.
        .append("create_time",     "long",    "standard", true)
        // The only reason this index exists. Analyzed with ik, which is what
        // makes a Chinese message findable by a fragment of itself.
        .append("content")
        .create();
}

}  // namespace chat_im
