-- Regression test for a reentrant type confusion in SPI result
-- conversion, reported privately by Ilyes Abbas.
--
-- plv8.execute(), plan.execute() and cursor.fetch() each save the row
-- count and build a Converter from SPI_tuptable->tupdesc once, then
-- read every row through the process-global SPI_tuptable.  Converting
-- a row assigns a JS object property, which walks the prototype chain
-- and can run arbitrary JS (an inherited setter, a Proxy trap, a
-- replaced JSON.parse, ...).  If that JS reenters SPI -- another
-- plv8.execute(), for instance -- it overwrites the global
-- SPI_tuptable/SPI_processed before the loop reads its next row, so
-- the rest of the outer conversion can read a different query's rows
-- through the first query's tuple descriptor (a Datum type confusion),
-- read past the end of the tuple table it actually holds, or
-- dereference a NULL SPI_tuptable outright.

-- 1. An inherited setter on the row object fires while building the
-- first row, then runs a nested query with a different physical
-- column type (float8 instead of int8).  The second row must still
-- come from the outer int8 query, not the nested float8 one.
CREATE FUNCTION spi_reentry_execute() RETURNS int8 AS $$
  let armed = true;
  Object.defineProperty(Object.prototype, 'a', {
    configurable: true,
    set(v) {
      Object.defineProperty(this, 'a', { value: v, enumerable: true });
      if (!armed) return;
      armed = false;
      plv8.execute("SELECT 1.0::float8 AS x FROM generate_series(1, 2)");
    }
  });
  try {
    const rows = plv8.execute(
      "SELECT (g * 7)::int8 AS a FROM generate_series(1, 2) g ORDER BY g");
    return rows[1].a;
  } finally {
    delete Object.prototype.a;
  }
$$ LANGUAGE plv8;

SELECT spi_reentry_execute();

-- 2. Same hazard reached through a setter on the result array itself
-- (Array.prototype) rather than a per-column name, so it does not
-- depend on knowing any column name in advance.
CREATE FUNCTION spi_reentry_array_proto() RETURNS text AS $$
  let armed = true;
  Object.defineProperty(Array.prototype, '0', {
    configurable: true,
    set(v) {
      Object.defineProperty(this, '0',
        { value: v, enumerable: true, writable: true, configurable: true });
      if (!armed) return;
      armed = false;
      plv8.execute("SELECT 'nested' AS s FROM generate_series(1, 2)");
    }
  });
  try {
    const rows = plv8.execute(
      "SELECT 'outer' AS s FROM generate_series(1, 2) ORDER BY 1");
    return rows[1].s;
  } finally {
    delete Array.prototype['0'];
  }
$$ LANGUAGE plv8;

SELECT spi_reentry_array_proto();

-- 3. The reentrant call is a pure utility statement, which leaves
-- SPI_tuptable NULL.  Before the fix this dereferenced a NULL tuple
-- table on the next row and crashed the backend outright.
CREATE FUNCTION spi_reentry_null_tuptable() RETURNS int AS $$
  Object.defineProperty(Object.prototype, 'a', {
    configurable: true,
    set(v) {
      delete Object.prototype.a;
      this.a = v;
      plv8.execute("SET application_name = 'spi_reentry_test'");
    }
  });
  const rows = plv8.execute(
    "SELECT g AS a FROM generate_series(1, 2) g ORDER BY g");
  return rows[1].a;
$$ LANGUAGE plv8;

SELECT spi_reentry_null_tuptable();

-- 4. plan.cursor().fetch(n): same hazard, and the array-returning path
-- used to re-read SPI_processed as its own loop bound on every
-- iteration, so a reentrant call growing it could walk past the end of
-- the tuple table fetch() actually allocated.
CREATE FUNCTION spi_reentry_cursor_fetch() RETURNS text AS $$
  let armed = true;
  Object.defineProperty(Object.prototype, 'a', {
    configurable: true,
    set(v) {
      Object.defineProperty(this, 'a', { value: v, enumerable: true });
      if (!armed) return;
      armed = false;
      plv8.execute("SELECT 99 FROM generate_series(1, 5)");
    }
  });
  try {
    const cur = plv8.prepare(
      "SELECT g AS a FROM generate_series(1, 2) g ORDER BY g").cursor();
    const rows = cur.fetch(2);
    return JSON.stringify(rows.map(r => r.a));
  } finally {
    delete Object.prototype.a;
  }
$$ LANGUAGE plv8;

SELECT spi_reentry_cursor_fetch();

-- 5. A property setter that throws during row conversion used to abort
-- the whole backend (V8's "Fatal error in v8::FromJust") instead of
-- raising a normal, catchable plv8/SQL error.
CREATE FUNCTION spi_reentry_throwing_setter() RETURNS int AS $$
  Object.defineProperty(Object.prototype, 'a', {
    configurable: true,
    set(v) { throw new Error('setter boom'); }
  });
  try {
    plv8.execute("SELECT 1 AS a");
  } finally {
    delete Object.prototype.a;
  }
  return 0;
$$ LANGUAGE plv8;

SELECT spi_reentry_throwing_setter();

DROP FUNCTION spi_reentry_execute();
DROP FUNCTION spi_reentry_array_proto();
DROP FUNCTION spi_reentry_null_tuptable();
DROP FUNCTION spi_reentry_cursor_fetch();
DROP FUNCTION spi_reentry_throwing_setter();
