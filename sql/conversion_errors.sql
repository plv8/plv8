-- Converting a JS value to a PostgreSQL one can run arbitrary JS: getters,
-- proxies, toString(), valueOf().  If that throws, it must be reported as an
-- ordinary error instead of crashing the backend.
CREATE TYPE conv_rec AS (a int, b text);
CREATE FUNCTION bad_value(kind text) RETURNS text AS $$
  globalThis.bad = {
    getter:   () => ({ get a() { throw new Error('getter'); }, b: 'x' }),
    nested:   () => ({ a: 1, b: { get c() { throw new Error('nested getter'); }, toString() { throw new Error('nested toString'); } } }),
    keys:     () => new Proxy({}, { ownKeys() { throw new Error('ownKeys'); } }),
    get:      () => new Proxy({ a: 1, b: 'x' }, { get() { throw new Error('proxy get'); } }),
    element:  () => Object.defineProperty([1, 2], 1, { get() { throw new Error('element'); } }),
    string:   () => ({ toString() { throw new Error('toString'); } }),
    symbol:   () => Symbol('s'),
    symbols:  () => [Symbol('s')],
    date:     () => Object.defineProperty(new Date(0), Symbol.toPrimitive, { value() { throw new Error('toPrimitive'); } }),
    falsy:    () => ({ get a() { throw undefined; }, b: 'x' }),
  }[kind]();
  return kind;
$$ LANGUAGE plv8;
CREATE FUNCTION bad_rec() RETURNS conv_rec AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_recs() RETURNS SETOF conv_rec AS $$ return [{ a: 1, b: 'ok' }, bad] $$ LANGUAGE plv8;
CREATE FUNCTION bad_set() RETURNS SETOF int AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_next() RETURNS SETOF conv_rec AS $$
  try { plv8.return_next(bad); } catch (e) { plv8.return_next({ a: 0, b: 'caught ' + e.message }); }
$$ LANGUAGE plv8;
CREATE FUNCTION bad_jsonb() RETURNS jsonb AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_json() RETURNS json AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_ints() RETURNS int[] AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_text() RETURNS text AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_ts() RETURNS timestamp AS $$ return bad $$ LANGUAGE plv8;
CREATE FUNCTION bad_date() RETURNS date AS $$ return bad $$ LANGUAGE plv8;
\set VERBOSITY terse
SELECT bad_value('getter');
SELECT bad_rec();
SELECT * FROM bad_recs();
SELECT * FROM bad_next();
SELECT bad_jsonb();
SELECT bad_json();
SELECT bad_value('nested');
SELECT bad_rec();
SELECT bad_jsonb();
SELECT bad_value('keys');
SELECT bad_rec();
SELECT bad_jsonb();
SELECT bad_value('get');
SELECT bad_rec();
SELECT bad_jsonb();
SELECT bad_value('element');
SELECT bad_ints();
SELECT * FROM bad_set();
SELECT bad_jsonb();
SELECT bad_value('string');
SELECT bad_text();
SELECT bad_value('symbol');
SELECT bad_text();
SELECT bad_value('symbols');
SELECT bad_ints();
SELECT bad_jsonb();
SELECT bad_value('falsy');
SELECT bad_rec();
-- a Date has a time value of its own, no JS needed
SELECT bad_value('date');
SELECT bad_ts(), bad_date(), bad_jsonb();

-- Arguments of the built-in functions.
DO $$
  var thrower = { toString() { throw new Error('toString'); }, valueOf() { throw new Error('valueOf'); } };
  var params = Object.defineProperty([1], 0, { get() { throw new Error('param getter'); } });
  var plan = plv8.prepare('SELECT $1::int AS i', ['int']);
  var cursor = plv8.prepare('SELECT 1 AS i').cursor();
  var tests = {
    'execute params': () => plv8.execute('SELECT $1::int', params),
    'execute param':  () => plv8.execute('SELECT $1::text', [thrower]),
    'plan.execute':   () => plan.execute(params),
    'plan.cursor':    () => plan.cursor(params),
    'prepare type':   () => plv8.prepare('SELECT $1', [thrower]),
    'prepare types':  () => plv8.prepare('SELECT $1', params),
    'quote_literal':  () => plv8.quote_literal(thrower),
    'quote_nullable': () => plv8.quote_nullable(Symbol()),
    'quote_ident':    () => plv8.quote_ident(Symbol()),
    'find_function':  () => plv8.find_function(thrower),
    'elog':           () => plv8.elog(thrower, 'message'),
    'cursor.fetch':   () => cursor.fetch(thrower),
    'cursor.move':    () => cursor.move(Symbol()),
  };
  for (var name in tests) {
    try { tests[name](); plv8.elog(NOTICE, name + ': no error'); } catch (e) { plv8.elog(NOTICE, name + ': ' + e.message); }
  }
  plv8.elog(NOTICE, 'still working', cursor.fetch().i, plan.execute([2])[0].i);
$$ LANGUAGE plv8;
CREATE FUNCTION bad_window() RETURNS text AS $$
  var w = plv8.get_window_object();
  try { w.get_func_arg_current(Symbol()); } catch (e) { return e.message; }
$$ LANGUAGE plv8 WINDOW;
SELECT bad_window() OVER ();

-- Setters that are inherited by the objects and arrays plv8 makes.  This
-- has to be undone in the same call, as it breaks everything else.
CREATE FUNCTION bad_setter(kind text) RETURNS text AS $$
  var proto = kind == 'array' ? Array.prototype : Object.prototype;
  var key = kind == 'array' ? 0 : kind;
  Object.defineProperty(proto, key, { set() { throw new Error('setter ' + kind); }, configurable: true });
  try {
    plv8.execute(kind == 'array' ? 'SELECT ARRAY[1, 2] AS x' : kind == 'k' ? 'SELECT \'{"k": 1}\'::jsonb AS x' : 'SELECT 1 / 0');
  } catch (e) {
    return e.message;
  } finally {
    delete proto[key];
  }
  return 'no error';
$$ LANGUAGE plv8;
SELECT bad_setter('array'), bad_setter('k'), bad_setter('detail');

-- Circular and very deep structures.
CREATE FUNCTION circular(kind text) RETURNS jsonb AS $$
  var o = { a: 1 }, a = [1], same = { b: 2 };
  if (kind == 'object') { o.o = { o: o }; return o; }
  if (kind == 'array') { a.push([a]); return a; }
  if (kind == 'deep') { for (var i = 0; i < 1000000; i++) a = [a]; return a; }
  return [same, same, { same: same }];
$$ LANGUAGE plv8;
SELECT circular('object');
SELECT circular('array');
SELECT circular('deep');
SELECT circular('not');

-- The plv8 global can be replaced, or even removed.
CREATE FUNCTION set_after_replace() RETURNS SETOF int AS $$ return [1, 2] $$ LANGUAGE plv8;
CREATE FUNCTION window_after_replace(a int) RETURNS int AS $$ return a $$ LANGUAGE plv8 WINDOW;
DO $$ globalThis.real_plv8 = plv8; plv8 = {}; $$ LANGUAGE plv8;
SELECT * FROM set_after_replace();
SELECT window_after_replace(3) OVER ();
DO $$ delete globalThis.plv8; $$ LANGUAGE plv8;
SELECT * FROM set_after_replace();
DO $$ globalThis.plv8 = real_plv8; plv8.elog(NOTICE, 'restored'); $$ LANGUAGE plv8;

-- plv8_reset() cannot pull the rug out from under a running function.
DO $$
  try { plv8.execute('SELECT plv8_reset()'); } catch (e) { plv8.elog(NOTICE, e.message); }
$$ LANGUAGE plv8;
-- A function that fails to compile isn't running.
CREATE FUNCTION syntax_error() RETURNS int AS $$ return ( $$ LANGUAGE plv8;
SELECT plv8_reset();
DO $$ plv8.elog(NOTICE, 'after reset', typeof real_plv8); $$ LANGUAGE plv8;

-- Empty external arrays.
CREATE FUNCTION ext_empty(a plv8_int4array) RETURNS plv8_int4array AS $$
  plv8.elog(NOTICE, a.constructor.name, a.length);
  return a;
$$ LANGUAGE plv8;
SELECT ext_empty('{}'::int[]), ext_empty('{7}'::int[]);

-- Dates.
SET TimeZone = 'UTC';
SET DateStyle = 'ISO';
CREATE FUNCTION to_d(v text) RETURNS date AS $$ return new Date(v) $$ LANGUAGE plv8;
CREATE FUNCTION to_ts(v text) RETURNS timestamptz AS $$ return new Date(v) $$ LANGUAGE plv8;
CREATE FUNCTION same_ts(v timestamptz) RETURNS timestamptz AS $$ return v $$ LANGUAGE plv8;
CREATE FUNCTION date_jsonb(kind text) RETURNS jsonb AS $$
  var d = new Date(0);
  return kind == 'array' ? [d, [d], { d: d }, new Date(NaN)] : d;
$$ LANGUAGE plv8;
SELECT v, to_d(v), to_ts(v) FROM (VALUES ('1969-12-31T23:59:59.999Z'), ('1970-01-01T12:00:00Z'),
  ('1999-12-31T00:00:00Z'), ('1999-12-31T12:00:00Z'), ('2000-01-01T00:00:00Z'), ('2001-02-03T23:59:59Z')) t(v);
SELECT to_d('garbage');
SELECT to_ts('garbage');
SELECT same_ts('infinity');
SELECT to_d('-271821-04-20T00:00:00Z');
SELECT to_ts('-271821-04-20T00:00:00Z');
SELECT date_jsonb('array'), date_jsonb('scalar');
RESET TimeZone;
RESET DateStyle;

-- MERGE ... RETURNING, on versions that have it.
CREATE TABLE conv_merge (a int);
DO $$
  var rows = [{ a: 1 }];
  if (plv8.execute("SELECT current_setting('server_version_num')::int AS v")[0].v >= 170000)
    rows = plv8.execute('MERGE INTO conv_merge USING (VALUES (1)) v(x) ON a = x ' +
      'WHEN NOT MATCHED THEN INSERT VALUES (x) RETURNING a');
  plv8.elog(NOTICE, JSON.stringify(rows));
$$ LANGUAGE plv8;

\set VERBOSITY default
DROP TABLE conv_merge;
DROP FUNCTION bad_setter(text), circular(text), set_after_replace(), window_after_replace(int),
  ext_empty(plv8_int4array), to_d(text), to_ts(text), same_ts(timestamptz), date_jsonb(text);
DROP FUNCTION bad_value(text), bad_rec(), bad_recs(), bad_set(), bad_next(),
  bad_jsonb(), bad_json(), bad_ints(), bad_text(), bad_ts(), bad_date(), bad_window();
DROP TYPE conv_rec;
