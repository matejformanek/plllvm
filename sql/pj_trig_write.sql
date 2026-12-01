--
-- pj_trig_write: assignments to a field of NEW, OLD or a record of a loop in
-- plpgsql_jit
--
-- Every value, message and CONTEXT is stock's.  Rows that name a path
-- (pj_expect) are silent on stock.  A level lives for a transaction, so calls
-- come in BEGIN blocks, and a function is compiled at its second call.
--
\getenv pj_lang PJ_LANG
\if :{?pj_lang}
\else
  \set pj_lang plpgsql
\endif
\pset format unaligned
\pset tuples_only on

CREATE FUNCTION pw_try(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text := ''; st text; m text; c text;
BEGIN
  FOR i IN 1..2 LOOP
    BEGIN EXECUTE q;
    EXCEPTION WHEN others THEN
      GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, m = MESSAGE_TEXT, c = PG_EXCEPTION_CONTEXT;
      r := r || st || ' ' || m || ' / ' || replace(c, E'\n', ' / ') || E'\n';
    END;
  END LOOP; RETURN r;
END $$;
CREATE FUNCTION pw_dump(t regclass) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN EXECUTE format('SELECT coalesce(string_agg(x::text, '' '' ORDER BY x::text), ''-'') FROM %s x', t) INTO r; RETURN r; END $$;

-- by value, by reference and NULL, the old values read in the same statements
CREATE TABLE pw_t (id int, a int, b text, c int);
CREATE FUNCTION pw_set() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  NEW.a := coalesce(OLD.a, 0) + NEW.a;
  NEW.b := coalesce(NEW.b, '') || 'x' || coalesce(OLD.b, '-');
  NEW.c := NULL;
  RETURN NEW;
END $$;
CREATE TRIGGER t_set BEFORE INSERT OR UPDATE ON pw_t FOR EACH ROW EXECUTE FUNCTION pw_set();
BEGIN;
INSERT INTO pw_t SELECT g, g, 'r' || g, g FROM generate_series(1, 3) g;
UPDATE pw_t SET a = a + 10, c = 5;
UPDATE pw_t SET b = 'q' WHERE id > 1;
SELECT pw_dump('pw_t');
COMMIT;
SELECT pj_expect('pw_set()', 'compiled') \gset

-- a write in BEFORE DELETE gives NEW a value, so the row is not skipped; an
-- AFTER trigger's write goes nowhere
CREATE TABLE pw_d (id int, a int);
CREATE FUNCTION pw_del() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW.a := OLD.a; RETURN NEW; END $$;
CREATE FUNCTION pw_aft() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW.a := 99; RAISE NOTICE '% %', NEW.a, OLD.a; RETURN NULL; END $$;
CREATE TRIGGER t_del BEFORE DELETE ON pw_d FOR EACH ROW EXECUTE FUNCTION pw_del();
CREATE TRIGGER t_aft AFTER UPDATE ON pw_d FOR EACH ROW EXECUTE FUNCTION pw_aft();
INSERT INTO pw_d SELECT g, g FROM generate_series(1, 3) g;
BEGIN;
UPDATE pw_d SET a = a + 1;
DELETE FROM pw_d;
SELECT pw_dump('pw_d');
COMMIT;
SELECT pj_expect('pw_del()', 'compiled'), pj_expect('pw_aft()', 'compiled') \gset

-- a column of a domain: its check is made
CREATE DOMAIN pw_dom AS int CHECK (VALUE > 0);
CREATE TABLE pw_m (id int, dm pw_dom);
CREATE FUNCTION pw_dm() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW.dm := NEW.id - 2; RETURN NEW; END $$;
CREATE TRIGGER t_dm BEFORE INSERT ON pw_m FOR EACH ROW EXECUTE FUNCTION pw_dm();
BEGIN;
INSERT INTO pw_m SELECT g, 1 FROM generate_series(3, 5) g;
SELECT pj_expect('pw_dm()', 'compiled') \gset
SELECT pw_try('INSERT INTO pw_m VALUES (1, 1)');
SELECT pw_dump('pw_m');
ROLLBACK;

-- the value is a copy: a variable that read the field before the write keeps
-- what it read, under the memory of the old value cleared
CREATE TABLE pw_c (id int, t text);
CREATE FUNCTION pw_cp() RETURNS trigger LANGUAGE :pj_lang AS $$
DECLARE v text;
BEGIN
  v := NEW.t;
  NEW.t := 'x';
  NEW.t := NEW.t || v;
  RAISE NOTICE '% %', v, NEW.t;
  RETURN NEW;
END $$;
CREATE TRIGGER t_cp BEFORE INSERT ON pw_c FOR EACH ROW EXECUTE FUNCTION pw_cp();
BEGIN;
INSERT INTO pw_c SELECT g, repeat('r', 20 * g) FROM generate_series(1, 3) g;
SELECT pw_dump('pw_c');
COMMIT;
SELECT pj_expect('pw_cp()', 'compiled') \gset

-- a call that leaves the code after a write: the interpreter starts it again
CREATE TABLE pw_r (id int, a int);
CREATE FUNCTION pw_late() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  NEW.a := NEW.a + 1;
  IF NEW.a = 100 THEN NEW.a := NEW.a * 2; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_late BEFORE INSERT ON pw_r FOR EACH ROW EXECUTE FUNCTION pw_late();
BEGIN;
INSERT INTO pw_r SELECT g, g FROM generate_series(1, 3) g;
INSERT INTO pw_r SELECT g, 99 FROM generate_series(4, 6) g;
INSERT INTO pw_r SELECT g, g FROM generate_series(7, 9) g;
SELECT pw_dump('pw_r');
COMMIT;
SELECT pj_expect('pw_late()', 'compiled') \gset

-- a field of a record of a loop, in a function that is no trigger
CREATE FUNCTION pw_loop(n int) RETURNS text LANGUAGE :pj_lang AS $$
DECLARE r record; s text := '';
BEGIN
  FOR r IN SELECT g AS a, 'v' || g AS b FROM generate_series(1, n) g LOOP
    r.a := r.a * 2;
    r.b := r.b || r.a;
    s := s || r.a || r.b || ' ';
  END LOOP;
  RETURN s;
END $$;
BEGIN;
SELECT pw_loop(3), pw_loop(3), pw_loop(11);
COMMIT;
SELECT pj_expect('pw_loop(int)', 'compiled') \gset

-- what is not compiled: a whole record, a field that is not there, a system
-- column
CREATE TABLE pw_n (id int, a int);
CREATE FUNCTION pw_no1() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW := ROW(1, 2); RETURN NEW; END $$;
CREATE FUNCTION pw_no2() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW.nofield := 1; RETURN NEW; END $$;
CREATE TABLE pw_n2 (id int, a int);
CREATE TABLE pw_n3 (id int, a int);
CREATE FUNCTION pw_no3() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NEW.ctid := NULL; RETURN NEW; END $$;
CREATE TRIGGER t_no1 BEFORE INSERT ON pw_n FOR EACH ROW EXECUTE FUNCTION pw_no1();
CREATE TRIGGER t_no2 BEFORE INSERT ON pw_n2 FOR EACH ROW EXECUTE FUNCTION pw_no2();
CREATE TRIGGER t_no3 BEFORE INSERT ON pw_n3 FOR EACH ROW EXECUTE FUNCTION pw_no3();
SELECT pw_try('INSERT INTO pw_n VALUES (1, 1)');
SELECT pw_try('INSERT INTO pw_n2 VALUES (1, 1)');
SELECT pw_try('INSERT INTO pw_n3 VALUES (1, 1)');
SELECT pj_expect('pw_no1()', 'declined:datum:record'),
       pj_expect('pw_no3()', 'declined:datum:system column') \gset
-- nor a record of a named type, which an OUT parameter is
CREATE FUNCTION pw_out(n int, OUT x pw_n) LANGUAGE :pj_lang AS $$
BEGIN x.a := n; END $$;
SELECT pw_out(1), pw_out(2);
SELECT pj_expect('pw_out(int)', 'declined:datum:record field') \gset

-- a statement trigger has no row: the record is not assigned, in the statement
CREATE TABLE pw_s (id int);
CREATE FUNCTION pw_st() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  RAISE NOTICE 'st';
  NEW.id := 1;
  RETURN NULL;
END $$;
CREATE TRIGGER t_st AFTER INSERT ON pw_s FOR EACH STATEMENT EXECUTE FUNCTION pw_st();
SELECT pw_try('INSERT INTO pw_s VALUES (1)');
SELECT pj_expect('pw_st()', 'compiled') \gset

-- a field of another type than the value's is cast by the plan: a typmod only,
-- a wider integer.  When the type of a column that is only written changes
-- after that, the value is cast to the new type, with the check of a domain,
-- and an error is the statement's
CREATE DOMAIN pw_low AS int CHECK (VALUE <> 9000);
CREATE TABLE pw_g (id int, a int8, b varchar(3));
CREATE FUNCTION pw_chg() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  NEW.a := NEW.id * 1000;
  NEW.b := TG_ARGV[0] || NEW.id;
  RETURN NEW;
END $$;
CREATE TRIGGER t_chg BEFORE INSERT ON pw_g FOR EACH ROW EXECUTE FUNCTION pw_chg('v');
BEGIN;
INSERT INTO pw_g SELECT g FROM generate_series(1, 3) g;
ALTER TABLE pw_g ALTER COLUMN a TYPE pw_low;
ALTER TABLE pw_g ALTER COLUMN b TYPE varchar(2);
INSERT INTO pw_g SELECT g FROM generate_series(4, 6) g;
SELECT pw_dump('pw_g');
SELECT pj_expect('pw_chg()', 'compiled') \gset
SELECT pw_try('INSERT INTO pw_g VALUES (10)');
SELECT pw_try('INSERT INTO pw_g VALUES (9)');
SELECT pj_expect('pw_chg()', 'compiled') \gset
ROLLBACK;
