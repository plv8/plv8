#!/usr/bin/env bash

# version is the first argument, passed in from Makefile; with --list as the
# second one, only print the names of the files that would be generated
VERSION=$1

older_versions=(1.5.0 1.5.1 1.5.2 1.5.3 1.5.4 1.5.5 1.5.6 1.5.7 2.0.0 2.0.1 2.0.2 2.0.3 2.1.0 2.1.1 2.1.2 2.3.0 2.3.1 2.3.2 2.3.3 2.3.4 2.3.5 2.3.6 2.3.7 2.3.8 2.3.9 2.3.10 2.3.11 2.3.12 2.3.13 2.3.14 2.3.15 3.0.0 3.0.1 3.1.0 3.1.1 3.1.2 3.1.3 3.1.4 3.1.5 3.1.6 3.1.7 3.1.8 3.1.9 3.1.10 3.2.0 3.2.1 3.2.2 3.2.3 3.2.4 3.2.5)

if [ "$2" = "--list" ]; then
	for i in ${older_versions[@]}; do
		echo upgrade/plv8--${i}--$VERSION.sql
	done
	exit
fi

# Every function in plv8.sql.common has to be updated here, or it keeps using
# the library of the old version.  What exists depends on more than the version
# that is upgraded from, as that may have been upgraded from yet another one.
for i in ${older_versions[@]}; do
cat > upgrade/plv8--${i}--$VERSION.sql << EOF
-- These come first: creating a plv8 function calls the validator, which would
-- need the old library otherwise.
CREATE OR REPLACE FUNCTION plv8_call_handler() RETURNS language_handler
 AS 'MODULE_PATHNAME' LANGUAGE C;
CREATE OR REPLACE FUNCTION plv8_inline_handler(internal) RETURNS void
 AS 'MODULE_PATHNAME' LANGUAGE C;
CREATE OR REPLACE FUNCTION plv8_call_validator(oid) RETURNS void
 AS 'MODULE_PATHNAME' LANGUAGE C;

CREATE OR REPLACE FUNCTION plv8_version ( )
RETURNS TEXT AS
\$\$
	return "$VERSION";
\$\$ LANGUAGE plv8;

-- 3.1.0 had an optional argument, which makes plv8_reset() ambiguous.
DROP FUNCTION IF EXISTS plv8_reset(text);
CREATE OR REPLACE FUNCTION plv8_reset() RETURNS void
 AS 'MODULE_PATHNAME' LANGUAGE C;

-- New in 3.0.0.  Privileges of an existing plv8_info() are left alone.
DO \$\$
BEGIN
	IF to_regprocedure('pg_catalog.plv8_info()') IS NULL THEN
		CREATE FUNCTION plv8_info() RETURNS JSON
		 AS 'MODULE_PATHNAME' LANGUAGE C;
		REVOKE ALL ON FUNCTION plv8_info() FROM PUBLIC;
	ELSE
		CREATE OR REPLACE FUNCTION plv8_info() RETURNS JSON
		 AS 'MODULE_PATHNAME' LANGUAGE C;
	END IF;

	IF to_regtype('pg_catalog.plv8_int8array') IS NULL THEN
		CREATE DOMAIN plv8_int8array AS int8[];
	END IF;
END
\$\$ LANGUAGE plpgsql;
EOF
done
