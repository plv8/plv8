-- Objects and values that scripts can hold on to for longer than the
-- PostgreSQL memory behind them, and conversions that can free it early.

-- A plan without explicit parameter types, kept across statements.
CREATE FUNCTION keep_plan() RETURNS int AS $$
  globalThis.kept_plan = plv8.prepare('SELECT $1::int + $2::int AS s');
  return kept_plan.execute([1, 2])[0].s;
$$ LANGUAGE plv8;
CREATE FUNCTION use_plan(filler text) RETURNS int AS $$
  var c = kept_plan.cursor([10, 20]);
  var s = c.fetch().s;
  c.close();
  return s + kept_plan.execute([3, 4])[0].s;
$$ LANGUAGE plv8;
SELECT keep_plan();
SELECT DISTINCT use_plan(repeat('x', n * 37)) FROM generate_series(1, 200) n;
-- Invalidate it, so that the query is analyzed again.
CREATE TABLE value_lifetime_t (a int);
DO $$ kept_plan.free(); globalThis.kept_plan = plv8.prepare('SELECT count(*)::int AS s FROM value_lifetime_t WHERE a = $1') $$ LANGUAGE plv8;
ALTER TABLE value_lifetime_t ADD COLUMN b int;
INSERT INTO value_lifetime_t VALUES (1, 1);
DO $$ plv8.elog(NOTICE, kept_plan.execute([1])[0].s); kept_plan.free(); $$ LANGUAGE plv8;
DROP TABLE value_lifetime_t;

-- A plan freed while it is being used: from a parameter's conversion ...
DO $$
  ['execute', 'cursor'].forEach(function (method) {
    [undefined, ['text', 'text']].forEach(function (types) {
      var sql = 'SELECT $1::text || $2::text AS s';
      var p = types ? plv8.prepare(sql, types) : plv8.prepare(sql);
      var r = p[method]([{ toString() { p.free(); return 'a'; } }, 'b']);
      plv8.elog(NOTICE, method, method == 'cursor' ? r.fetch().s : r[0].s);
      try { p.execute(['a', 'b']); } catch (e) { plv8.elog(NOTICE, 'freed plan rejected'); }
    });
  });
$$ LANGUAGE plv8;
-- ... and from the query itself, with the plan in use more than once.
CREATE FUNCTION free_plan(n int) RETURNS int AS $$
  if (n > 0) return 1 + nested_plan.execute([n - 1])[0].r;
  nested_plan.free();
  return 0;
$$ LANGUAGE plv8;
DO $$
  globalThis.nested_plan = plv8.prepare('SELECT free_plan($1) AS r FROM generate_series(1, 1)');
  plv8.elog(NOTICE, nested_plan.execute([3])[0].r);
$$ LANGUAGE plv8;

-- A parameter that cannot be converted is an exception like any other.
DO $$
  var p = plv8.prepare('SELECT $1::int AS i', ['int']);
  ['execute', 'cursor'].forEach(function (method) {
    try { p[method](['abc']); } catch (e) { plv8.elog(NOTICE, method, e.message); }
  });
  plv8.elog(NOTICE, p.execute([5])[0].i);
  p.free();
$$ LANGUAGE plv8;

-- A window object kept after its window function call has ended.
CREATE FUNCTION keep_window() RETURNS int AS $$
  globalThis.kept_window = plv8.get_window_object();
  return kept_window.get_current_position();
$$ LANGUAGE plv8 WINDOW;
CREATE FUNCTION use_window(filler text) RETURNS text AS $$
  try { return kept_window.get_partition_row_count(); } catch (e) { return e.message; }
$$ LANGUAGE plv8;
CREATE FUNCTION use_window_w(filler text) RETURNS text AS $$
  try { return kept_window.get_func_arg_current(0); } catch (e) { return e.message; }
$$ LANGUAGE plv8 WINDOW;
SELECT keep_window() OVER () FROM generate_series(1, 3);
SELECT DISTINCT use_window(repeat('x', n * 13)) FROM generate_series(1, 700) n;
SELECT DISTINCT use_window_w(repeat('x', n * 13)) OVER () FROM generate_series(1, 200) n;
-- The same when the call ended in an error caught by somebody else.
CREATE FUNCTION fail_window() RETURNS int AS $$
  globalThis.kept_window = plv8.get_window_object();
  plv8.prepare('SELECT $1', ['no_such_type']);
$$ LANGUAGE plv8 WINDOW;
DO $$
BEGIN
  BEGIN
    PERFORM fail_window() OVER ();
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE '%', SQLERRM;
  END;
  RAISE NOTICE '%', use_window('');
END
$$;

-- An unknown type in plv8.prepare() is an exception like any other, too.  It
-- used to skip all cleanup, leaving return_next() with a dangling pointer.
CREATE FUNCTION fail_srf() RETURNS SETOF int AS $$
  plv8.return_next(1);
  plv8.prepare('SELECT $1', ['no_such_type']);
$$ LANGUAGE plv8;
CREATE FUNCTION stray_return_next() RETURNS text AS $$
  try { plv8.return_next(5); return 'accepted'; } catch (e) { return e.message; }
$$ LANGUAGE plv8;
SELECT * FROM fail_srf();
SELECT stray_return_next();
DO $$
  for (var i = 0; i < 3; i++) {
    try { plv8.prepare('SELECT $1', ['no_such_type']); } catch (e) { plv8.elog(NOTICE, e.message); }
  }
$$ LANGUAGE plv8;

-- So are errors from cursors, and the function can carry on after them.
CREATE FUNCTION close_kept_cursor() RETURNS int AS $$ return kept_cursor.close(); $$ LANGUAGE plv8;
DO $$
  var p = plv8.prepare('SELECT x, 1 / (x - 2) AS y FROM generate_series(1, 3) x');
  [c => c.fetch(), c => c.fetch(5), c => c.move(5)].forEach(function (use) {
    var c = p.cursor();
    if (use.toString().indexOf('5') < 0) plv8.elog(NOTICE, 'first row', c.fetch().x);
    try { use(c); plv8.elog(NOTICE, 'no error'); } catch (e) { plv8.elog(NOTICE, e.message, e.sqlerrcode); }
    try { c.fetch(); plv8.elog(NOTICE, 'no error'); } catch (e) { plv8.elog(NOTICE, 'failed cursor rejected'); }
    c.close();
    plv8.elog(NOTICE, 'still running', plv8.execute('SELECT 1 AS one')[0].one);
  });
  p.free();
  // closing a cursor from its own query is not possible
  globalThis.kept_cursor = plv8.prepare('SELECT close_kept_cursor()').cursor();
  try { kept_cursor.fetch(); plv8.elog(NOTICE, 'no error'); } catch (e) { plv8.elog(NOTICE, 'active cursor not closed'); }
  kept_cursor.close();
$$ LANGUAGE plv8;
-- An error nobody catches in JS must leave V8 usable for the next one.
CREATE FUNCTION fail_cursor() RETURNS int AS $$
  return plv8.prepare('SELECT 1 / (x - 1) AS y FROM generate_series(1, 3) x').cursor().fetch().y;
$$ LANGUAGE plv8;
DO $$
BEGIN
  PERFORM fail_cursor();
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE '%', SQLERRM;
END
$$;
DO $$ try { plv8.execute('SELECT 1 / 0'); } catch (e) { plv8.elog(NOTICE, e.message); } $$ LANGUAGE plv8;

-- The external array domains as return types.
CREATE FUNCTION ret_int2(a plv8_int2array) RETURNS plv8_int2array AS $$ a[0] = 9; return a $$ LANGUAGE plv8;
CREATE FUNCTION ret_int4(a plv8_int4array) RETURNS plv8_int4array AS $$ a[0] = 9; return a $$ LANGUAGE plv8;
CREATE FUNCTION ret_int8(a plv8_int8array) RETURNS plv8_int8array AS $$ a[0] = 9n; return a $$ LANGUAGE plv8;
CREATE FUNCTION ret_float4(a plv8_float4array) RETURNS plv8_float4array AS $$ a[0] = 9.5; return a $$ LANGUAGE plv8;
CREATE FUNCTION ret_float8(a plv8_float8array) RETURNS plv8_float8array AS $$ a[0] = 9.5; return a $$ LANGUAGE plv8;
CREATE FUNCTION ret_plain() RETURNS plv8_int4array AS $$ return [1, null, '3'] $$ LANGUAGE plv8;
CREATE FUNCTION ret_wrong(a plv8_int4array) RETURNS plv8_float8array AS $$ return a $$ LANGUAGE plv8;
SELECT ret_int2('{1,2,3}'::int2[]), ret_int4('{1,2,3}'::int4[]), ret_int8('{1,2,3}'::int8[]);
SELECT ret_float4('{1,2,3}'::float4[]), ret_float8('{1,2,3}'::float8[]), ret_plain();
SELECT ret_wrong('{1,2,3}'::int4[]);

-- jsonb has no \u0000; it used to read past the end of the string instead.
CREATE FUNCTION nul_jsonb(kind text) RETURNS jsonb AS $$
  var s = 'x\u0000' + 'A'.repeat(1000);
  return kind == 'key' ? { [s]: 1 } : kind == 'value' ? { a: s } : kind == 'elem' ? [s] : s;
$$ LANGUAGE plv8;
SELECT nul_jsonb('key');
SELECT nul_jsonb('value');
SELECT nul_jsonb('elem');
SELECT nul_jsonb('scalar');
DO $$
  try { plv8.execute('SELECT $1::jsonb', [{ a: '\u0000' }]); } catch (e) { plv8.elog(NOTICE, e.message, e.detail); }
$$ LANGUAGE plv8;

DROP FUNCTION keep_plan(), use_plan(text), free_plan(int), keep_window(),
  use_window(text), use_window_w(text), fail_window(),
  fail_srf(), stray_return_next(), close_kept_cursor(), fail_cursor(),
  ret_int2(plv8_int2array), ret_int4(plv8_int4array), ret_int8(plv8_int8array),
  ret_float4(plv8_float4array), ret_float8(plv8_float8array), ret_plain(),
  ret_wrong(plv8_int4array), nul_jsonb(text);
