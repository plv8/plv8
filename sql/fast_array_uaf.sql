-- Regression test for a stale-pointer use-after-free in the plv8_*array
-- fast-array conversion, reported privately by Ilyes Abbas.
--
-- CreateExternalArray() copies a PostgreSQL array's element bytes into a
-- V8 typed array's own backing store, which stays valid for as long as
-- the JS object is reachable, but it also used to store the *original*
-- PostgreSQL allocation's native pointer, and ToArrayDatum() returned
-- that pointer directly whenever the value was handed back as an array
-- of the same element type -- without any check that the PostgreSQL
-- allocation it pointed to was still alive. A typed array stashed in a
-- JS global (surviving past the statement that created it) could later
-- be returned after its original PostgreSQL memory context was long gone
-- and that space reused by something else entirely, making PLV8 return
-- whatever unrelated bytes now occupy that memory instead of the array's
-- real contents.

CREATE FUNCTION fast_array_uaf_hold(a plv8_int4array) RETURNS integer AS $$
  globalThis.fast_array_uaf_saved = a;
  return a.length;
$$ LANGUAGE plv8;

CREATE FUNCTION fast_array_uaf_groom(payload bytea) RETURNS integer[] AS $$
  return globalThis.fast_array_uaf_saved;
$$ LANGUAGE plv8;

CREATE FUNCTION fast_array_uaf_clear() RETURNS void AS $$
  globalThis.fast_array_uaf_saved = null;
$$ LANGUAGE plv8;

SELECT fast_array_uaf_hold(ARRAY[11, 22, 33, 44]::plv8_int4array);

-- Decoding this bytea reuses the allocator slot the saved array's
-- original PostgreSQL allocation occupied. The saved array must still
-- read back as {11,22,33,44} -- not whatever bytes this unrelated bytea
-- argument now occupies.
SELECT fast_array_uaf_groom(
  decode('010000000000000017000000030000000100000041414141424242424343434300000000', 'hex')
);

SELECT fast_array_uaf_clear();

DROP FUNCTION fast_array_uaf_hold(plv8_int4array);
DROP FUNCTION fast_array_uaf_groom(bytea);
DROP FUNCTION fast_array_uaf_clear();
