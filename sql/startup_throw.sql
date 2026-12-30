-- A plv8.start_proc that throws at run time must raise an ordinary error, not
-- abort the backend.
--
-- The JavaScript context is built the first time a plv8 function runs in a
-- session, and that is when the start proc runs.  The call handler and the
-- validator built it before their C++ try block, so a js_error thrown by the
-- start proc escaped uncaught and the backend died; only the inline handler
-- (DO) was safe.  start_proc is superuser-only; the regression role is one.
CREATE FUNCTION throwing_start() RETURNS void LANGUAGE plv8 AS
  $$ throw new Error('from start_proc') $$;
CREATE FUNCTION plain_fn() RETURNS int LANGUAGE plv8 AS $$ return 1 $$;
CREATE FUNCTION definer_fn() RETURNS int LANGUAGE plv8 SECURITY DEFINER AS $$ return 1 $$;

-- the call handler, in a fresh session so no context exists yet
\c
SET plv8.start_proc = 'throwing_start';
SELECT plain_fn();

-- a SECURITY DEFINER call, likewise
\c
SET plv8.start_proc = 'throwing_start';
SELECT definer_fn();

-- the validator (CREATE FUNCTION builds the context to compile the body)
\c
SET plv8.start_proc = 'throwing_start';
CREATE FUNCTION made_during_bad_start() RETURNS int LANGUAGE plv8 AS $$ return 3 $$;

-- the inline handler, which was already safe
\c
SET plv8.start_proc = 'throwing_start';
DO $$ var x = 1 $$ LANGUAGE plv8;

-- the backend is still alive, and plv8 works once the start proc is cleared
\c
RESET plv8.start_proc;
SELECT plain_fn();

DROP FUNCTION IF EXISTS made_during_bad_start();
DROP FUNCTION throwing_start(), plain_fn(), definer_fn();
