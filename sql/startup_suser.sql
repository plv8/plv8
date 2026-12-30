-- plv8.start_proc is settable only by superusers.
--
-- As PGC_USERSET it let a less-privileged role choose the function that runs as
-- the owner of a newly created JavaScript context -- with SET before a
-- superuser-owned SECURITY DEFINER call, or ALTER DATABASE/ROLE ... SET -- so
-- that role's own code ran as the context's owner, typically a superuser.
--
-- The library is loaded into this session first (an empty DO), so the setting
-- is the real GUC and not an unapplied placeholder that anyone may write.
DO $$ $$ LANGUAGE plv8;

CREATE ROLE plv8_startup_unpriv;
SET ROLE plv8_startup_unpriv;
-- every way a non-superuser might set it is refused
SET plv8.start_proc = 'evil';
SET plv8.start_proc TO DEFAULT;
RESET plv8.start_proc;
SELECT set_config('plv8.start_proc', 'evil', false);
ALTER ROLE plv8_startup_unpriv SET plv8.start_proc = 'evil';
RESET ROLE;

-- a superuser can still set it, and it is empty by default
SHOW plv8.start_proc;
SET plv8.start_proc = 'startup';
SHOW plv8.start_proc;
RESET plv8.start_proc;

DROP ROLE plv8_startup_unpriv;
