#pragma once
// Elasticsearch access layer: index creation, document upsert, bounded search.
//
// ES holds a DERIVED view here, never the truth. Everything indexed is also in
// MySQL, which is what makes the index rebuildable and what makes an indexing
// failure a repairable degradation rather than data loss. Nothing in this file
// should ever become the only copy of anything.
#include <string>
#include <vector>
#include <memory>
#include <json/json.h>
#include <cpr/response.h>
#include <elasticlient/client.h>
#include "logger.hpp"

namespace chat_im {

// ============================================================================
//  JSON helpers
// ============================================================================

inline bool jsonSerialize(const Json::Value &val, std::string &out) {
    Json::StreamWriterBuilder swb;
    swb["indentation"] = "";  // compact: this goes on the wire, not to a human
    std::unique_ptr<Json::StreamWriter> sw(swb.newStreamWriter());
    std::stringstream ss;
    if (sw->write(val, &ss) != 0) {
        LOG_ERROR("failed to serialize json");
        return false;
    }
    out = ss.str();
    return true;
}

inline bool jsonDeserialize(const std::string &src, Json::Value &val) {
    Json::CharReaderBuilder crb;
    std::unique_ptr<Json::CharReader> cr(crb.newCharReader());
    std::string errs;
    if (cr->parse(src.c_str(), src.c_str() + src.size(), &val, &errs) == false) {
        LOG_ERROR("failed to parse json: {}", errs);
        return false;
    }
    return true;
}

class ESClientFactory {
public:
    static std::shared_ptr<elasticlient::Client> create(
        const std::vector<std::string> &host_list) {
        return std::make_shared<elasticlient::Client>(host_list);
    }
};

inline bool esStatusOk(const cpr::Response &rsp) {
    return rsp.status_code >= 200 && rsp.status_code < 300;
}

// ============================================================================
//  Index creation
// ============================================================================

// Builds and issues a `PUT /<index>` with explicit mappings.
//
// Mappings are declared rather than left to dynamic mapping because the two
// field kinds here need opposite treatment:
//   - `keyword`: stored verbatim, matched only in full. Right for ids -- a
//     session id must match exactly, never partially.
//   - `text` + an analyzer: split into terms and matched per term. Right for
//     message bodies, which is the only reason this index exists.
// Letting ES guess would map ids as text too, so a session id would be
// tokenised and one session's filter could match another's messages.
class ESIndex {
public:
    ESIndex(const std::shared_ptr<elasticlient::Client> &client,
            const std::string &name, const std::string &type = "_doc")
        : _name(name), _type(type), _client(client) {
        // ik_max_word segments Chinese aggressively (many overlapping terms),
        // which favours recall -- the right trade for chat search, where users
        // type fragments. Requires the analysis-ik plugin.
        Json::Value analyzer;
        analyzer["ik"]["tokenizer"] = "ik_max_word";
        _settings["analysis"]["analyzer"] = analyzer;
    }

    // `searchable == false` emits ES's `index: false` -- stored and returnable
    // but not queryable.
    //
    // ⚠️ Not `enabled: false`, which is what it looks like it should be:
    // `enabled` is only accepted on `object` fields and on `_source`, so
    // putting it on a keyword makes ES reject the whole mapping with
    // "unknown parameter [enabled] on mapper [...] of type [keyword]".
    //
    // `analyzer` is only emitted for text fields, for the same reason: an
    // analyzer on a keyword field is meaningless (keywords are not analyzed)
    // and ES rejects it too.
    ESIndex &append(const std::string &key,
                    const std::string &type = "text",
                    const std::string &analyzer = "ik",
                    bool searchable = true) {
        Json::Value field;
        field["type"] = type;
        if (type == "text") field["analyzer"] = analyzer;
        if (searchable == false) field["index"] = false;
        _properties[key] = field;
        return *this;
    }

    // Returns true if the index exists afterwards -- including when it already
    // existed. Startup must be repeatable: a service restarting against a live
    // cluster is normal, and treating "already there" as a failure would mean
    // no instance could ever be restarted.
    bool create() {
        Json::Value mappings;
        mappings["dynamic"] = true;
        mappings["properties"] = _properties;

        Json::Value root;
        root["settings"] = _settings;
        root["mappings"] = mappings;

        std::string body;
        if (jsonSerialize(root, body) == false) return false;

        try {
            auto rsp = _client->performRequest(
                elasticlient::Client::HTTPMethod::PUT, _name, body);
            if (esStatusOk(rsp)) return true;
            // 400 with resource_already_exists_exception is the expected reply
            // on a restart, not an error.
            if (rsp.status_code == 400 &&
                rsp.text.find("resource_already_exists_exception") != std::string::npos) {
                LOG_INFO("index {} already exists", _name);
                return true;
            }
            LOG_ERROR("failed to create index {}: {} {}", _name, rsp.status_code, rsp.text);
            return false;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to create index {}: {}", _name, e.what());
            return false;
        }
    }

private:
    std::string _name;
    std::string _type;
    Json::Value _settings;
    Json::Value _properties;
    std::shared_ptr<elasticlient::Client> _client;
};

// ============================================================================
//  Document upsert
// ============================================================================

// Indexing with an explicit document id makes the write idempotent: the same
// message indexed twice overwrites one document instead of producing two. That
// matters because at-least-once delivery guarantees this will happen.
class ESInsert {
public:
    ESInsert(const std::shared_ptr<elasticlient::Client> &client,
             const std::string &name, const std::string &type = "_doc")
        : _name(name), _type(type), _client(client) {}

    template <typename T>
    ESInsert &append(const std::string &key, const T &val) {
        _item[key] = val;
        return *this;
    }

    bool insert(const std::string &id) {
        std::string body;
        if (jsonSerialize(_item, body) == false) return false;
        try {
            auto rsp = _client->index(_name, _type, id, body);
            if (esStatusOk(rsp) == false) {
                LOG_ERROR("failed to index doc {}: {} {}", id, rsp.status_code, rsp.text);
                return false;
            }
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to index doc {}: {}", id, e.what());
            return false;
        }
    }

private:
    std::string _name;
    std::string _type;
    Json::Value _item;
    std::shared_ptr<elasticlient::Client> _client;
};

class ESRemove {
public:
    ESRemove(const std::shared_ptr<elasticlient::Client> &client,
             const std::string &name, const std::string &type = "_doc")
        : _name(name), _type(type), _client(client) {}

    bool remove(const std::string &id) {
        try {
            auto rsp = _client->remove(_name, _type, id);
            if (esStatusOk(rsp) == false) {
                LOG_ERROR("failed to delete doc {}: {} {}", id, rsp.status_code, rsp.text);
                return false;
            }
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to delete doc {}: {}", id, e.what());
            return false;
        }
    }

private:
    std::string _name;
    std::string _type;
    std::shared_ptr<elasticlient::Client> _client;
};

// ============================================================================
//  Search
// ============================================================================

struct ESSearchResult {
    Json::Value hits;           // array of raw ES hits
    bool        has_more = false;
    bool        ok       = false;
};

// ★ `size` is MANDATORY on this builder -- there is no default and no way to
// omit it.
//
// Elasticsearch returns 10 hits when a query does not say otherwise. A search
// wrapper that never sets `size` therefore truncates every result set at 10
// with no error, no warning and nothing in the log: a user searching a common
// word simply never learns that the other 400 matches exist. Silent truncation
// is worse than an error, because nothing anywhere indicates that the answer is
// incomplete.
//
// To report `has_more` without a second round trip, the query asks for size+1
// and the extra hit -- if it comes back -- is dropped after setting the flag.
class ESSearch {
public:
    ESSearch(const std::shared_ptr<elasticlient::Client> &client,
             const std::string &name, int size, const std::string &type = "_doc")
        : _name(name), _type(type), _size(size), _client(client) {}

    // Exact, whole-value match. For keyword fields (ids).
    ESSearch &appendMustTerm(const std::string &key, const std::string &val) {
        Json::Value field, term;
        field[key] = val;
        term["term"] = field;
        _must.append(term);
        return *this;
    }

    // Analyzed match. For text fields (message bodies).
    ESSearch &appendMustMatch(const std::string &key, const std::string &val) {
        Json::Value field, match;
        field[key] = val;
        match["match"] = field;
        _must.append(match);
        return *this;
    }

    // Alternatives: a hit needs to satisfy at least one of them.
    //
    // ⚠️ `should` alone does NOT filter when a `must` or `filter` clause is also
    // present -- Elasticsearch then treats should clauses as scoring hints and
    // returns documents matching none of them. search() therefore emits
    // minimum_should_match=1 whenever any should clause was added, which is the
    // only way this builder can mean what its name says.
    ESSearch &appendShouldMatch(const std::string &key, const std::string &val) {
        Json::Value field, match;
        field[key] = val;
        match["match"] = field;
        _should.append(match);
        return *this;
    }

    ESSearch &appendShouldTerm(const std::string &key, const std::string &val) {
        Json::Value field, term;
        field[key] = val;
        term["term"] = field;
        _should.append(term);
        return *this;
    }

    // Exclusion. Used to keep the searcher out of their own results.
    ESSearch &appendMustNotTerm(const std::string &key, const std::string &val) {
        Json::Value field, term;
        field[key] = val;
        term["term"] = field;
        _must_not.append(term);
        return *this;
    }

    // Sort newest-first. Chat search wants time order, not relevance order:
    // "what did we say about X" is nearly always answered by the most recent
    // mention, and an unsorted result set is not paginable at all.
    ESSearch &sortByTimeDesc() {
        Json::Value order, entry;
        order["order"] = "desc";
        entry["create_time"] = order;
        _sort.append(entry);
        return *this;
    }

    ESSearchResult search() {
        ESSearchResult out;

        Json::Value cond;
        if (_must.empty() == false)     cond["must"] = _must;
        if (_must_not.empty() == false) cond["must_not"] = _must_not;
        if (_should.empty() == false) {
            cond["should"] = _should;
            // Without this, should clauses only influence ranking and every
            // document in the index comes back.
            cond["minimum_should_match"] = 1;
        }
        Json::Value query;
        query["bool"] = cond;

        Json::Value root;
        root["query"] = query;
        root["size"] = _size + 1;  // one extra, purely to detect has_more
        if (_sort.empty() == false) root["sort"] = _sort;

        std::string body;
        if (jsonSerialize(root, body) == false) return out;

        cpr::Response rsp;
        try {
            rsp = _client->search(_name, _type, body);
        } catch (const std::exception &e) {
            LOG_ERROR("search on {} failed: {}", _name, e.what());
            return out;
        }
        if (esStatusOk(rsp) == false) {
            LOG_ERROR("search on {} failed: {} {}", _name, rsp.status_code, rsp.text);
            return out;
        }

        Json::Value parsed;
        if (jsonDeserialize(rsp.text, parsed) == false) return out;

        Json::Value hits = parsed["hits"]["hits"];
        if (hits.isArray() == false) {
            LOG_ERROR("search response has no hits array");
            return out;
        }
        if (static_cast<int>(hits.size()) > _size) {
            out.has_more = true;
            hits.resize(_size);  // discard the probe hit
        }
        out.hits = hits;
        out.ok = true;
        return out;
    }

private:
    std::string _name;
    std::string _type;
    int         _size;
    Json::Value _must;
    Json::Value _must_not;
    Json::Value _should;
    Json::Value _sort;
    std::shared_ptr<elasticlient::Client> _client;
};

// Force a refresh so everything indexed so far becomes searchable immediately.
//
// ES is NEAR-real-time: an indexed document is invisible to search until the
// next refresh, which by default is up to a second away. Production does not
// care -- a message becoming searchable a second late is unnoticeable, and
// forcing a refresh per write would wreck indexing throughput. TESTS care very
// much: "index a message, then search for it" fails every time without this,
// and the failure looks like a bug in the query rather than a timing artefact.
inline bool esRefresh(const std::shared_ptr<elasticlient::Client> &client,
                      const std::string &index) {
    try {
        auto rsp = client->performRequest(
            elasticlient::Client::HTTPMethod::POST, index + "/_refresh", "");
        if (esStatusOk(rsp) == false) {
            LOG_ERROR("failed to refresh index {}: {}", index, rsp.status_code);
            return false;
        }
        return true;
    } catch (const std::exception &e) {
        LOG_ERROR("failed to refresh index {}: {}", index, e.what());
        return false;
    }
}

}  // namespace chat_im
