--
-- pj_records: FOR over a query into a record variable in a plpgsql_jit
-- function
--
-- Every value, message and CONTEXT is stock's.  Rows that name a path
-- (pj_expect) and counters (pj_delta) are silent on stock.  A level, and the
-- records in it, lives for a transaction, so calls come in BEGIN blocks.  A
-- compiled call that raises leaves the rest of its transaction to PL/pgSQL.
--
\getenv pj_lang PJ_LANG
\if :{?pj_lang}
\else
  \set pj_lang plpgsql
\endif
\pset format unaligned
\pset tuples_only on

CREATE TYPE pr_ty AS (a int, b text);
CREATE TABLE pr_u (a int, b text, n int) WITH (autovacuum_enabled = false);
INSERT INTO pr_u SELECT i, 'r' || i, 0 FROM generate_series(1, 12) i;
CREATE TABLE pr_k (a int) WITH (autovacuum_enabled = false);
CREATE TABLE pr_v (k int) WITH (autovacuum_enabled = false);
INSERT INTO pr_k VALUES (1), (2);
INSERT INTO pr_v VALUES (1);
ANALYZE pr_u, pr_k, pr_v;
-- three calls, so that the function is compiled for the one that is shown
CREATE FUNCTION pr_w(q text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN FOR i IN 1..3 LOOP EXECUTE q; END LOOP; END $$;
CREATE FUNCTION pr_try(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text; st text; m text; c text;
BEGIN EXECUTE q INTO r; RETURN r;
EXCEPTION WHEN others THEN GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, m = MESSAGE_TEXT, c = PG_EXCEPTION_CONTEXT;
  RETURN concat_ws(' / ', st || ' ' || m, replace(c, E'\n', ' / '));
END $$;
CREATE FUNCTION pr_compiled(VARIADIC fns regprocedure[]) RETURNS void LANGUAGE sql AS
  $$SELECT pj_expect(f, 'compiled') FROM unnest(fns) f$$;

-- fields by name, of several types, NULLs among them, in loops of 0, 1, 10 and
-- 61 rows; of two columns of a name, the first; a field as the result, from
-- inside a loop
CREATE FUNCTION pr_fields(n int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; acc int8 := 0; f float8 := 0; q numeric := 0; s text := ''; k int := 0;
BEGIN
  IF n < 0 THEN
    FOR r IN SELECT g AS a, 'q' || g AS t FROM generate_series(1, 11) g LOOP IF r.a = -n THEN RETURN r.t; END IF; END LOOP;
  END IF;
  FOR r IN SELECT -g AS b, g AS a, g::int8 * 2 AS i, g / 8.0::float8 AS fl, g * 1.5 AS nu, ('v' || g)::varchar(8) AS vc,
      g % 3 = 0 AS bo, nullif(g % 4, 0) AS nn, 0 AS a FROM generate_series(1, n) g LOOP
    acc := acc + r.a * r.i + r.b + coalesce(r.nn, 100); f := f + r.fl; q := q + r.nu;
    IF r.bo THEN s := right(s || r.vc, 8); END IF; IF r.nn IS NULL THEN k := k + 1; END IF;
  END LOOP; RETURN concat_ws('/', acc, f, q, s, k);
END $$;
-- fields in a statement of the body, which writes the table scanned, and in
-- the query of a FOR nested in it, also one into the same record; a read after
-- a statement
CREATE FUNCTION pr_upd(m int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; x record; s text := '';
BEGIN
  FOR r IN SELECT a, b FROM pr_u WHERE a <= m ORDER BY a LOOP
    UPDATE pr_u SET n = n + r.a WHERE a = r.a;
    FOR x IN SELECT n FROM pr_u WHERE a = r.a AND b = r.b LOOP s := s || r.b || ':' || x.n || ' '; END LOOP;
    FOR r IN SELECT b || '!' AS b FROM pr_u WHERE a = r.a LOOP NULL; END LOOP; s := s || r.b;
  END LOOP; RETURN s;
END $$;
-- two shapes into one record; a loop of no rows leaves a row of NULLs; the
-- record whole, in the loop and after it; one that is never used
CREATE FUNCTION pr_f(x record) RETURNS text LANGUAGE plpgsql STABLE AS 'BEGIN RETURN x::text; END';
CREATE FUNCTION pr_shapes(n int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; unused record; s text := '';
BEGIN
  FOR r IN SELECT g AS a, 'x' || g AS b FROM generate_series(1, 11) g LOOP s := r.a || r.b; END LOOP;
  FOR r IN SELECT 'y' || g AS b, g AS a FROM generate_series(1, n) g LOOP s := s || r.a || r.b || pr_f(r); END LOOP;
  RETURN concat_ws('/', s, r.a, r.b, r IS NULL, row_to_json(r));
END $$;
-- a block starts its record NULL at every entry
CREATE FUNCTION pr_init(n int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE s text := '';
BEGIN
  FOR i IN 1..n LOOP DECLARE r record; BEGIN
    s := s || coalesce(r::text, '-'); FOR r IN SELECT i AS a LOOP s := s || r::text; END LOOP;
  END; END LOOP; RETURN s;
END $$;
-- two levels of one function, each with its record, read by the executor
-- beside an array that is assigned in place
CREATE FUNCTION pr_nest(d int) RETURNS text LANGUAGE :pj_lang STABLE AS $$
DECLARE r record; s text := ''; arr text[] := '{}';
BEGIN
  FOR r IN SELECT g AS a, 'n' || d AS b FROM generate_series(1, 2) g LOOP
    IF d < 3 THEN s := s || pr_nest(d + 1); END IF;
    arr := array_append(arr, row_to_json(r)::text || r.b);
  END LOOP; RETURN s || array_to_string(arr, '');
END $$;
BEGIN;
SELECT pr_w('SELECT pr_fields(5), pr_upd(3), pr_shapes(2), pr_init(2), pr_nest(1)') \gset
SELECT string_agg(pr_fields(n), ' ' ORDER BY n) FROM unnest(ARRAY[-11,0,1,10,61]) n;
SELECT pr_upd(11);
SELECT pr_shapes(0), pr_shapes(3), pr_shapes(0);
SELECT pr_init(3), pr_init(2), md5(pr_nest(1));
SET LOCAL plan_cache_mode = force_custom_plan;
SELECT pr_upd(2);
COMMIT;
SELECT pr_compiled('pr_fields(int)', 'pr_upd(int)', 'pr_shapes(int)', 'pr_init(int)', 'pr_nest(int)') \gset

-- RETURN of a field, of the record as a composite type and as the OUT
-- parameter: unassigned it is NULL, after no rows a row of NULLs
CREATE FUNCTION pr_ret(n int, k int) RETURNS pr_ty LANGUAGE :pj_lang AS $$
DECLARE r record;
BEGIN
  IF k < 0 THEN RETURN r; END IF;
  FOR r IN SELECT g AS a, 'q' || g AS b FROM generate_series(1, n) g LOOP IF r.a = k THEN RETURN r; END IF; END LOOP; RETURN r;
END $$;
CREATE FUNCTION pr_out(n int, OUT r record) LANGUAGE :pj_lang AS $$
BEGIN FOR r IN SELECT g AS a, 'o' || g AS b FROM generate_series(1, n) g LOOP NULL; END LOOP; RAISE NOTICE '%', r; END $$;
SELECT pr_w('SELECT pr_ret(3, 2), pr_ret(3, 0), pr_ret(3, -1), pr_out(2)') \gset
BEGIN;
SELECT pr_ret(11, 11), pr_ret(3, 0), pr_ret(0, 0), pr_ret(3, -1) IS NULL, pr_out(3), pr_out(0);
COMMIT;
SELECT pr_compiled('pr_ret(int,int)', 'pr_out(int)') \gset

-- a record that no loop has assigned, in a level that a call before used: the
-- 55000, or what raises before it in the order of the expression.  Every
-- expression is planned by a second iteration, which has the record.  Shape 4:
-- a condition read again after the record changed
CREATE FUNCTION pr_order(x int, shape int, k int) RETURNS int LANGUAGE :pj_lang AS $$
DECLARE r record; y int;
BEGIN
  IF shape = 4 THEN
    FOR r IN SELECT 1 AS a LOOP WHILE r.a = 1 LOOP FOR r IN SELECT * FROM pr_k WHERE false LOOP NULL; END LOOP; y := 1; END LOOP; END LOOP;
    RETURN y;
  END IF;
  FOR i IN 1..2 LOOP
    IF i >= k THEN
      IF shape = 1 THEN y := 1 / x + r.f; ELSIF shape = 2 THEN y := r.f + 1 / x; ELSE y := r.f; END IF;
    END IF;
    FOR r IN SELECT 7 AS f LOOP NULL; END LOOP;
  END LOOP; RETURN y;
END $$;
SELECT pr_w('SELECT pr_order(1, g, 2) FROM generate_series(1, 4) g') \gset
BEGIN;
SELECT string_agg(pr_order(1, g, 2)::text, ',') FROM generate_series(1, 3) g;
SELECT pr_try('SELECT pr_order(0, 3, 1)');
COMMIT;
SELECT pr_compiled('pr_order(int,int,int)') \gset
SELECT pr_try('SELECT pr_order(0, 1, 1)');
SELECT pr_compiled('pr_order(int,int,int)') \gset
SELECT pr_try('SELECT pr_order(0, 2, 1)');
SELECT pr_compiled('pr_order(int,int,int)') \gset

-- a column that changes its type or its name between calls: a statement of
-- the body that SPI analyses again takes the new type; the others raise where
-- PL/pgSQL does, after an earlier failing step too
CREATE FUNCTION pr_spi() RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; n int; s text := '';
BEGIN
  FOR r IN SELECT a FROM pr_k ORDER BY a LOOP
    SELECT count(*)::int INTO n FROM pr_k WHERE a = r.a;
    s := s || r.a || ':' || n || ' ';
  END LOOP; RETURN s;
END $$;
CREATE FUNCTION pr_other(x int) RETURNS int LANGUAGE :pj_lang AS $$
DECLARE r record; y int;
BEGIN
  FOR r IN SELECT * FROM pr_k LOOP SELECT 1 / x INTO y FROM pr_v WHERE k = r.a; END LOOP; RETURN y;
END $$;
SELECT pr_w('SELECT pr_spi(), pr_other(1)') \gset
BEGIN;
SELECT pr_spi();
ALTER TABLE pr_k ALTER a TYPE int8;
SELECT pr_try('SELECT pr_spi()');
COMMIT;
SELECT pr_compiled('pr_spi()') \gset
SET plan_cache_mode = force_custom_plan;
SELECT pr_try('SELECT pr_other(0)');
SELECT pr_compiled('pr_other(int)') \gset
RESET plan_cache_mode;
SELECT pr_try('SELECT pr_other(1)');
SELECT pr_compiled('pr_other(int)') \gset
ALTER TABLE pr_k ALTER a TYPE int;
SELECT pr_w('SELECT pr_other(1), pr_order(0, 4, 0)') \gset
ALTER TABLE pr_k RENAME a TO z;
SELECT pr_try('SELECT pr_other(1)');
SELECT pr_compiled('pr_other(int)') \gset
SELECT pr_try('SELECT pr_order(0, 4, 0)');
SELECT pr_compiled('pr_order(int,int,int)') \gset
ALTER TABLE pr_k RENAME z TO a;

-- a record target takes any result: no translation for a new column
CREATE FUNCTION pr_wide() RETURNS int LANGUAGE :pj_lang AS $$
DECLARE r record; s int := 0;
BEGIN
  FOR r IN SELECT * FROM pr_k LOOP s := s + r.a; END LOOP; RETURN s;
END $$;
SELECT pr_w('SELECT pr_wide()') \gset
SELECT pj_mark() \gset
ALTER TABLE pr_k ADD c text DEFAULT 'c';
ANALYZE pr_k;
SELECT pr_wide(), pr_wide();
SELECT pj_delta(2, 0, NULL, 0, 0) \gset
SELECT pr_compiled('pr_wide()') \gset

-- a field in a statement for SPI is read when PL/pgSQL reads it, and a
-- variable beside it has the value the code has given it.  Shape 4: the plan
-- is custom or generic as in PL/pgSQL (a custom one raises 22012 for a query
-- of no rows).  Shape 5: variables, also at the open of a nested loop.  Shape
-- 6: a statement outside the loops over the record, unassigned (55000), after
-- a loop, after one of other columns (42703).  Shapes 1 to 3, with the column
-- renamed: the planner of a custom plan passes over a field the record lacks,
-- the executor and the open of a nested loop raise, so a statement that reads
-- no row returns, and what an earlier step raises comes first
CREATE TABLE pr_n (a int) WITH (autovacuum_enabled = false);
CREATE TABLE pr_e (k int) WITH (autovacuum_enabled = false);
INSERT INTO pr_n VALUES (1);
ANALYZE pr_n, pr_e;
CREATE FUNCTION pr_lazy(shape int, x int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; q record; y int; v int := 0; s text := '';
BEGIN
  IF shape <= 3 THEN
    FOR r IN SELECT * FROM pr_n LOOP
      IF shape = 1 THEN SELECT count(*)::int INTO y FROM pr_e WHERE k = r.a;
      ELSIF shape = 2 THEN SELECT count(*)::int + 1 / x INTO y FROM pr_e WHERE k = r.a;
      ELSE FOR q IN SELECT 1 / x AS v FROM pr_e WHERE k = r.a LOOP NULL; END LOOP;
      END IF;
    END LOOP;
  ELSIF shape = 4 THEN
    FOR r IN SELECT 1 AS a LOOP SELECT 1 / x INTO y FROM pr_e WHERE k = r.a; END LOOP;
  ELSIF shape = 5 THEN
    FOR r IN SELECT g AS a FROM generate_series(1, x) g LOOP
      v := v * 10 + r.a;
      SELECT s || v || '+' || r.a INTO s;
      FOR q IN SELECT v + r.a AS w LOOP s := s || '=' || q.w || ' '; END LOOP;
    END LOOP;
  ELSE
    IF x = 1 THEN FOR r IN SELECT 1 AS a LOOP NULL; END LOOP;
    ELSIF x = 2 THEN FOR r IN SELECT 5 AS z LOOP NULL; END LOOP; END IF;
    SELECT count(*)::int INTO y FROM pr_v WHERE k = r.a;
  END IF;
  RETURN concat_ws('/', shape, y, s);
END $$;
SELECT pr_w('SELECT pr_lazy(g, 1) FROM generate_series(1, 6) g') \gset
SELECT pr_try('SELECT pr_lazy(6, 2)'), pr_lazy(5, 1) \gset
SELECT pj_mark() \gset
SELECT pr_try('SELECT pr_lazy(4, 0)');
SELECT pr_try('SELECT pr_lazy(4, 1)');
SELECT pr_try('SELECT pr_lazy(4, 1)');
SELECT pr_try('SELECT pr_lazy(4, 0)');
SELECT pr_lazy(5, 3);
SELECT pr_try('SELECT pr_lazy(6, 0)');
SELECT pr_try('SELECT pr_lazy(6, 1)');
SELECT pr_try('SELECT pr_lazy(6, 2)');
SET plan_cache_mode = force_custom_plan;
SELECT pr_lazy(5, 4);
SELECT pr_try('SELECT pr_lazy(6, 0)');
ALTER TABLE pr_n RENAME a TO z;
SELECT pr_try('SELECT pr_lazy(1, 1)');
SELECT pr_try('SELECT pr_lazy(2, 0)');
SELECT pr_try('SELECT pr_lazy(2, 1)');
SELECT pr_try('SELECT pr_lazy(3, 0)');
SELECT pr_try('SELECT pr_lazy(3, 1)');
SET plan_cache_mode = force_generic_plan;
SELECT pr_try('SELECT pr_lazy(1, 1)');
SELECT pr_try('SELECT pr_lazy(2, 0)');
SELECT pr_try('SELECT pr_lazy(3, 1)');
SELECT pj_delta(18, NULL, NULL, 0, 0) \gset
SELECT pr_compiled('pr_lazy(int,int)') \gset
RESET plan_cache_mode;

-- what stays declined: a record of a named type as the target, a record with a
-- default, a record as a scalar result
CREATE FUNCTION pr_no2(OUT p pr_ty) LANGUAGE :pj_lang AS $$
BEGIN FOR p IN SELECT 1, 'x' LOOP NULL; END LOOP; END $$;
CREATE FUNCTION pr_no3() RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record := ROW(1); BEGIN RETURN r::text; END $$;
CREATE FUNCTION pr_no4() RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; BEGIN FOR r IN SELECT 4 LOOP NULL; END LOOP; RETURN r; END $$;
SELECT pr_w('SELECT pr_no2(), pr_no3(), pr_no4()') \gset
SELECT pr_no2(), pr_no3(), pr_no4();
SELECT pj_expect('pr_no2()', 'declined:fors:target'), pj_expect('pr_no3()', 'declined:datum:record'),
  pj_expect('pr_no4()', 'declined:datum:record') \gset
