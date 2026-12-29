-- Regression test for a cross-wrapper (PreparedPlan / Cursor /
-- WindowObject) receiver confusion, reported privately by Ilyes Abbas.
--
-- plv8's window object methods, plv8.return_next() and
-- plv8.get_window_object() all unwrapped args.This()'s internal fields
-- without checking that the receiver actually was the expected wrapper
-- kind. Function.prototype.call lets JS invoke any native method with
-- any receiver, so e.g. a PreparedPlan could stand in for a WindowObject.
-- For the window object case this was reachable through a plain
-- read-only accessor (get_current_position()) and crashed the backend
-- outright: PG_WINDOW_OBJECT() is a bare field-offset cast with no type
-- tag check, and the Asserts that would normally catch a bogus
-- WindowObject are compiled out in production builds.
--
-- PreparedPlan and Cursor methods were already guarded against this
-- (see plv8_CheckPlanObject()/plv8_CheckCursorObject()); this test also
-- re-confirms that direction still holds.

CREATE FUNCTION wrapper_receiver_probe() RETURNS text
LANGUAGE plv8 WINDOW AS $$
  function probe(label, fn) {
    try {
      fn();
      return label + ': NOT REJECTED';
    } catch (e) {
      return label + ': rejected (' + e.message + ')';
    }
  }

  const plan = plv8.prepare('SELECT 1 AS marker');
  const cur = plan.cursor();
  const win = plv8.get_window_object();
  const results = [];

  // Window object methods called with the wrong receiver.
  results.push(probe('win.get_current_position.call(plan)',
    function () { win.get_current_position.call(plan); }));
  results.push(probe('win.get_partition_row_count.call(cur)',
    function () { win.get_partition_row_count.call(cur); }));
  results.push(probe('win.set_partition_local.call(plan, {})',
    function () { win.set_partition_local.call(plan, {}); }));
  results.push(probe('win.rows_are_peers.call(cur, 0, 0)',
    function () { win.rows_are_peers.call(cur, 0, 0); }));
  results.push(probe('win.get_func_arg_current.call(plan, 0)',
    function () { win.get_func_arg_current.call(plan, 0); }));

  // plv8.return_next() / plv8.get_window_object() called with the wrong
  // receiver (they expect the main plv8 object).
  results.push(probe('plv8.return_next.call(plan, {})',
    function () { plv8.return_next.call(plan, {}); }));
  results.push(probe('plv8.get_window_object.call(cur)',
    function () { plv8.get_window_object.call(cur); }));

  // The other direction: plan/cursor methods called with a window
  // object, or with each other's wrapper, as the receiver.
  results.push(probe('plan.cursor.call(win)',
    function () { plan.cursor.call(win); }));
  results.push(probe('cur.fetch.call(win)',
    function () { cur.fetch.call(win); }));
  results.push(probe('plan.cursor.call(cur)',
    function () { plan.cursor.call(cur); }));
  results.push(probe('cur.fetch.call(plan)',
    function () { cur.fetch.call(plan); }));

  cur.close();
  plan.free();

  return results.join('\n');
$$;

SELECT wrapper_receiver_probe() OVER ();

DROP FUNCTION wrapper_receiver_probe();
