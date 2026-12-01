--
-- pj_fors_once: what a compiled FOR over a query does with the plan of its
-- query, and what it counts
--
-- Expected from plllvm, not from stock PL/pgSQL, and run in one variant only.
-- The query of a FOR is one execution of SPI however many rows it has.
--
SET plllvm.regress_test_mode = on;
\set VERBOSITY terse

CREATE FUNCTION pfo_try(q text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN EXECUTE q; RETURN 'ok';
EXCEPTION WHEN others THEN RETURN SQLSTATE || ' ' || SQLERRM; END $$;
CREATE TABLE pfo_one (k int);
INSERT INTO pfo_one VALUES (1);
ANALYZE pfo_one;

-- the stand-in estate: the open of the portal analyses the query again, and
-- reads the variables through the hooks of PL/pgSQL (pj_sql_replan does it at
-- every open, and resets every plan, so the function has no expression of
-- its own that would miss)
CREATE FUNCTION pfo_re(n int, t text) RETURNS int LANGUAGE plpgsql_jit AS $$
DECLARE a int; x int;
BEGIN
  FOR a IN SELECT g FROM generate_series(1, n) g, pfo_one WHERE tag <> t LOOP
    SELECT coalesce(x, 0) + a INTO x FROM pfo_one WHERE tag <> t;
  END LOOP;
  RETURN x;
END $$;
ALTER TABLE pfo_one ADD COLUMN tag text DEFAULT '1';
SELECT pfo_re(11, 'x'), pfo_re(61, 'x'), pfo_re(0, 'x');
SELECT pj_expect('pfo_re(integer,text)', 'compiled') \gset
SET plllvm.debug_inject = pj_sql_replan;
SELECT pj_mark() \gset
SELECT pfo_re(11, 'x'), pfo_re(61, 'x'), pfo_re(0, 'x'), pfo_re(61, '1');
SELECT pj_delta(4, 0, NULL, 0, 0, NULL, 76, 0);
RESET plllvm.debug_inject;

-- records: the analysis again types each field from the record that the loop
-- has just filled, also at the open of a nested loop
CREATE FUNCTION pfo_rec(n int) RETURNS text LANGUAGE plpgsql_jit AS $$
DECLARE r record; x record; c int; s text := '';
BEGIN
  FOR r IN SELECT g AS a, 'r' || g AS b FROM generate_series(1, n) g LOOP
    SELECT count(*)::int INTO c FROM pfo_one WHERE k <= r.a AND tag <> r.b;
    FOR x IN SELECT r.b || c AS b FROM pfo_one LOOP s := s || x.b; END LOOP;
  END LOOP;
  RETURN s;
END $$;
SELECT pfo_rec(3), pfo_rec(3), pfo_rec(3);
SET plllvm.debug_inject = pj_sql_replan;
SELECT pj_mark() \gset
SELECT pfo_rec(11);
SELECT pj_delta(1, 0, NULL, 0, 0, NULL, 23);
SELECT pj_expect('pfo_rec(integer)', 'compiled') \gset
RESET plllvm.debug_inject;

-- a privilege lost inside the query: the next fetch, whether the open's or a
-- later batch's, finds it and raises 42501 at once, as for a statement (see
-- pj_sql_once); PL/pgSQL keeps the state it built and answers.  The callee
-- revokes above 100: the first row for m = 1000, which the loop leaves at
-- once, and the 11th, in the second batch, for m = 10
CREATE ROLE regress_pfo_r1;
CREATE FUNCTION pfo_rev(k int) RETURNS int LANGUAGE plpgsql VOLATILE SECURITY DEFINER AS $$
BEGIN
  IF k > 100 THEN EXECUTE 'REVOKE EXECUTE ON FUNCTION int4pl(int4, int4) FROM PUBLIC'; END IF;
  RETURN k;
END $$;
CREATE FUNCTION pfo_revw(k int) RETURNS int LANGUAGE plpgsql STABLE AS $$
BEGIN RETURN pfo_rev(k); END $$;
CREATE FUNCTION pfo_t2(n int, m int) RETURNS int LANGUAGE plpgsql_jit AS $$
DECLARE a int; s int := 0;
BEGIN
  FOR a IN SELECT pfo_revw(g * m) FROM generate_series(1, n) g LOOP
    s := s + 1;
    EXIT WHEN m > 100;
  END LOOP;
  RETURN s;
END $$;
GRANT EXECUTE ON FUNCTION pfo_t2(int, int) TO regress_pfo_r1;
SELECT pfo_t2(5, 1), pfo_t2(5, 1), pfo_t2(5, 1);
SELECT pj_expect('pfo_t2(integer,integer)', 'compiled') \gset
BEGIN;
SET ROLE regress_pfo_r1;
SELECT pfo_try('SELECT pfo_t2(5, 1000)');
ROLLBACK;
BEGIN;
SET ROLE regress_pfo_r1;
SELECT pfo_try('SELECT pfo_t2(30, 10)');
ROLLBACK;
GRANT EXECUTE ON FUNCTION int4pl(int4, int4) TO PUBLIC;
DROP OWNED BY regress_pfo_r1;
DROP ROLE regress_pfo_r1;
