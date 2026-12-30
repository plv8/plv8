-- Signal handling (#622).  plv8 replaces PostgreSQL's signal handlers while
-- it runs JavaScript; they must work again afterwards ...
CREATE FUNCTION spin(ms int) RETURNS text AS $$
  var end = Date.now() + ms;
  while (Date.now() < end) {}
  return 'not interrupted';
$$ LANGUAGE plv8;
SELECT spin(0);
SET statement_timeout = '300ms';
SELECT pg_sleep(20);
-- ... and plv8's own must be in place for every call, not just the first.
SELECT spin(20000);
SELECT spin(20000);
SELECT spin(20000);
SELECT pg_sleep(20);
RESET statement_timeout;
SELECT spin(0);
DROP FUNCTION spin(int);
