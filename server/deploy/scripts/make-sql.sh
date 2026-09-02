#!/usr/bin/env bash
# Assemble deploy/sql/10-schema.sql from the schema ODB generates.
#
# The schema is not written by hand anywhere in this project: it is derived from
# the C++ object model in server/odb/*.hxx by the ODB compiler, and lands in
# build/generated/*.sql. Hand-copying it into a deployment directory would
# create a second definition that drifts the first time a column is added, so
# it is concatenated by this script and regenerated rather than edited.
#
# The output IS committed even though it is generated: bringing up the stack
# must not require a build directory to exist first, and having the schema in
# one readable file is worth something on its own.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
myim=$(dirname "$here")
gen=${BUILD_DIR:-$myim/build}/generated

# Ordered by owning service, so the file reads like the system does. There are
# no foreign keys between them -- ownership is enforced in the services, since
# these tables are only in one database because one MySQL is cheaper to run than
# three, not because they are one schema.
order="user user_index_backlog relation friend_apply chat_session chat_session_member message index_backlog"

out=$here/sql/10-schema.sql
{
    cat <<'HEADER'
-- GENERATED FILE -- do not edit.
--
--   Regenerate with:  deploy/scripts/make-sql.sh
--   Source of truth:  server/odb/*.hxx, compiled by the ODB compiler into
--                     build/generated/*.sql
--
-- Executed once by the MySQL image, from /docker-entrypoint-initdb.d, and only
-- while the data directory is empty. The DROP TABLE statements ODB emits are
-- therefore harmless here -- but they are also the reason this file must never
-- be run as a migration against a database that already holds anything.
HEADER
    for t in $order; do
        src=$gen/$t.sql
        [[ -f $src ]] || { echo "missing $src -- build the project first" >&2; exit 1; }
        echo
        echo "-- ${t} ------------------------------------------------------------"
        grep -v '^/\*' "$src" | grep -v '^ \*' | sed '/^$/N;/\n$/D'
    done
} > "$out"

echo "wrote $out ($(grep -c 'CREATE TABLE' "$out") tables, $(wc -l < "$out") lines)"
