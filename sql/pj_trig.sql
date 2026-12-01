--
-- pj_trig: trigger functions in plpgsql_jit
--
-- Every value, message and CONTEXT is stock's.  Rows that name a path
-- (pj_expect, pt_entries) are silent on stock.  A level lives for a
-- transaction, so calls come in BEGIN blocks.  A function is compiled at its
-- second call, so a row fires its trigger three times.  A trigger of a
-- function that compiled may not write (T3): the write rows decline.
--
\getenv pj_lang PJ_LANG
\if :{?pj_lang}
\else
  \set pj_lang plpgsql
\endif
\pset format unaligned
\pset tuples_only on

-- pt_entries: n entries of fn (one per trigger, and so per partition) ended
-- in path, and translated tr times in all (NULL: not asserted).  The one entry
-- of pj_expect would pass for any of them.
CREATE FUNCTION pt_entries(fn regprocedure, path text, n int, tr int8 DEFAULT NULL)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  got int;
  trs int8;
BEGIN
  IF current_setting('plllvm.plpgsql_jit', true) IS NULL
     OR NOT current_setting('plllvm.plpgsql_jit')::bool
     OR current_setting('debug_discard_caches')::int > 0 THEN
    RETURN;
  END IF;
  EXECUTE 'SELECT count(*) FILTER (WHERE last_path = $2), sum(translations) FROM plllvm_pj_status($1)'
    INTO got, trs USING fn, path;
  IF got <> n OR (tr IS NOT NULL AND trs <> tr) THEN
    RAISE EXCEPTION 'pt_entries(%): % entries in %, % translations, expected % and %',
      fn, got, path, trs, n, tr;
  END IF;
END $$;
CREATE FUNCTION pt_w(q text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN FOR i IN 1..3 LOOP EXECUTE q; END LOOP; END $$;
CREATE FUNCTION pt_try(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text := ''; st text; m text; c text;
BEGIN
  FOR i IN 1..3 LOOP
    BEGIN EXECUTE q;
    EXCEPTION WHEN others THEN
      GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, m = MESSAGE_TEXT, c = PG_EXCEPTION_CONTEXT;
      r := r || st || ' ' || m || ' / ' || replace(c, E'\n', ' / ') || E'\n';
    END;
  END LOOP; RETURN r;
END $$;

-- the matrix: BEFORE and AFTER, row and statement, INSERT, UPDATE, DELETE and
-- TRUNCATE, an INSTEAD OF trigger.  TG_* and the fields of NEW and OLD (the
-- one of the other event reads NULL), and the row that a BEFORE trigger forms
-- of the table's own type, which the table then holds.
CREATE TABLE pt_t (id int, a int, b text) WITH (autovacuum_enabled = false);
CREATE VIEW pt_v AS SELECT * FROM pt_t;
CREATE TABLE pt_x (id int);
CREATE FUNCTION pt_bef() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  RETURN ROW(NEW.id, coalesce(OLD.a, 0) + NEW.a,
             concat_ws(':', TG_NAME, TG_OP, TG_WHEN, TG_LEVEL, TG_TABLE_NAME, OLD.b))::pt_t;
END $$;
CREATE FUNCTION pt_aft() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% % % % % %', TG_NAME, TG_WHEN, TG_OP, TG_LEVEL, NEW.id, OLD.id; RETURN NULL; END $$;
CREATE FUNCTION pt_stmt() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% % % %', TG_NAME, TG_WHEN, TG_OP, TG_LEVEL; RETURN NULL; END $$;
CREATE FUNCTION pt_io() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% % % %', TG_WHEN, TG_OP, NEW.id, OLD.id; RETURN NEW; END $$;
CREATE TRIGGER t_bef BEFORE INSERT OR UPDATE OR DELETE ON pt_t FOR EACH ROW EXECUTE FUNCTION pt_bef();
CREATE TRIGGER t_aft AFTER INSERT OR UPDATE OR DELETE ON pt_t FOR EACH ROW EXECUTE FUNCTION pt_aft();
CREATE TRIGGER t_bs BEFORE INSERT OR UPDATE OR DELETE ON pt_t FOR EACH STATEMENT EXECUTE FUNCTION pt_stmt();
CREATE TRIGGER t_as AFTER INSERT OR UPDATE OR DELETE ON pt_t FOR EACH STATEMENT EXECUTE FUNCTION pt_stmt();
CREATE TRIGGER t_tr BEFORE TRUNCATE ON pt_x FOR EACH STATEMENT EXECUTE FUNCTION pt_stmt();
CREATE TRIGGER t_io INSTEAD OF INSERT OR UPDATE OR DELETE ON pt_v FOR EACH ROW EXECUTE FUNCTION pt_io();
BEGIN;
INSERT INTO pt_t SELECT g, g, 'r' FROM generate_series(1, 3) g;
UPDATE pt_t SET a = a + 10;
UPDATE pt_t SET a = a + 10;
DELETE FROM pt_t WHERE id = 1;
SELECT string_agg(a || '=' || b, ' ' ORDER BY id) FROM pt_t;
COMMIT;
BEGIN;
INSERT INTO pt_v SELECT g, g, 'v' FROM generate_series(1, 3) g;
UPDATE pt_v SET a = a + 1;
DELETE FROM pt_v;
SELECT pt_w('TRUNCATE pt_x');
COMMIT;
SELECT pt_entries('pt_bef()', 'compiled', 1), pt_entries('pt_aft()', 'compiled', 1),
  pt_entries('pt_stmt()', 'compiled', 3), pt_entries('pt_io()', 'compiled', 1) \gset

-- BEFORE DELETE RETURN NEW: NEW is empty, so the row is skipped; and a
-- BEFORE STATEMENT trigger's row is ignored
CREATE TABLE pt_d (id int);
CREATE TABLE pt_s (id int);
CREATE FUNCTION pt_skip() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RETURN NEW; END $$;
CREATE FUNCTION pt_srow() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RETURN ROW(1)::pt_s; END $$;
CREATE TRIGGER t_skip BEFORE DELETE ON pt_d FOR EACH ROW EXECUTE FUNCTION pt_skip();
CREATE TRIGGER t_srow BEFORE INSERT ON pt_s FOR EACH STATEMENT EXECUTE FUNCTION pt_srow();
INSERT INTO pt_d SELECT g FROM generate_series(1, 3) g;
BEGIN;
DELETE FROM pt_d;
SELECT count(*) FROM pt_d;
SELECT pt_w('INSERT INTO pt_s VALUES (2)');
SELECT count(*) FROM pt_s;
COMMIT;
SELECT pt_entries('pt_skip()', 'compiled', 1), pt_entries('pt_srow()', 'compiled', 1) \gset

-- a stored generated column reads NULL in the NEW of a BEFORE UPDATE
CREATE TABLE pt_g (id int, a int, g int GENERATED ALWAYS AS (a * 10) STORED);
CREATE FUNCTION pt_gen() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% % % %', TG_OP, NEW.a, NEW.g, OLD.g; RETURN NEW; END $$;
CREATE TRIGGER t_gen BEFORE INSERT OR UPDATE ON pt_g FOR EACH ROW EXECUTE FUNCTION pt_gen();
BEGIN;
INSERT INTO pt_g (id, a) SELECT g, g FROM generate_series(1, 3) g;
UPDATE pt_g SET a = a + 1;
SELECT string_agg(g::text, ',' ORDER BY id) FROM pt_g;
COMMIT;
SELECT pt_entries('pt_gen()', 'compiled', 1) \gset

-- a result of another row type, with an attribute map (the table has a
-- dropped column), and one that does not match
CREATE TABLE pt_m (id int, junk int, a int);
ALTER TABLE pt_m DROP COLUMN junk;
CREATE TYPE pt_mty AS (id int, a int);
CREATE TYPE pt_bad AS (id int, a text);
CREATE FUNCTION pt_map() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RETURN ROW(NEW.id, NEW.a + 5)::pt_mty; END $$;
CREATE FUNCTION pt_mis() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RETURN ROW(NEW.id, 'x')::pt_bad; END $$;
CREATE TABLE pt_n2 (id int, a int);
CREATE TRIGGER t_map BEFORE INSERT ON pt_m FOR EACH ROW EXECUTE FUNCTION pt_map();
CREATE TRIGGER t_mis BEFORE INSERT ON pt_n2 FOR EACH ROW EXECUTE FUNCTION pt_mis();
BEGIN;
INSERT INTO pt_m SELECT g, g FROM generate_series(1, 3) g;
INSERT INTO pt_m SELECT g, g FROM generate_series(4, 6) g;
SELECT string_agg(a::text, ',' ORDER BY id) FROM pt_m;
COMMIT;
SELECT pt_try('INSERT INTO pt_n2 VALUES (1, 1)');
SELECT pt_entries('pt_map()', 'compiled', 1) \gset
SELECT pt_entries('pt_mis()', 'compiled', 1) \gset

-- the end of the body: no RETURN; RETURN NULL skips the row
CREATE TABLE pt_r (id int);
CREATE FUNCTION pt_noret() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN NULL; END $$;
CREATE FUNCTION pt_null() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RETURN NULL; END $$;
CREATE TABLE pt_r2 (id int);
CREATE TRIGGER t_noret BEFORE INSERT ON pt_r FOR EACH ROW EXECUTE FUNCTION pt_noret();
CREATE TRIGGER t_null BEFORE INSERT ON pt_r2 FOR EACH ROW EXECUTE FUNCTION pt_null();
SELECT pt_try('INSERT INTO pt_r VALUES (1)');
BEGIN;
INSERT INTO pt_r2 SELECT g FROM generate_series(1, 3) g;
SELECT count(*) FROM pt_r2;
COMMIT;
SELECT pt_entries('pt_noret()', 'compiled', 1), pt_entries('pt_null()', 'compiled', 1) \gset

-- the arguments and names of the trigger, on every row of a block; a read-only
-- query and a tree for the executor that name NEW and TG_*
CREATE TABLE pt_a (id int);
CREATE TABLE pt_look (op text, id int);
INSERT INTO pt_look SELECT 'INSERT', g FROM generate_series(1, 5) g;
CREATE FUNCTION pt_args() RETURNS trigger LANGUAGE :pj_lang AS $$
DECLARE n int;
BEGIN
  SELECT count(*)::int INTO n FROM pt_look WHERE op = TG_OP AND id <= NEW.id;
  RAISE NOTICE '% % % % % %', TG_ARGV[0], TG_ARGV[1], TG_NARGS, format('%s:%s', TG_NAME, NEW.id), n, TG_TABLE_SCHEMA;
  RETURN NEW;
END $$;
CREATE TRIGGER t_args BEFORE INSERT ON pt_a FOR EACH ROW EXECUTE FUNCTION pt_args('x', 'y z');
BEGIN;
INSERT INTO pt_a SELECT g FROM generate_series(1, 3) g;
INSERT INTO pt_a SELECT g FROM generate_series(4, 6) g;
COMMIT;
SELECT pt_entries('pt_args()', 'compiled', 1) \gset

-- a statement that writes declines, one that names NEW or nothing alike
CREATE TABLE pt_audit (op text, id int);
CREATE TABLE pt_b (id int);
CREATE FUNCTION pt_wr() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN INSERT INTO pt_audit VALUES (TG_OP, NEW.id); RETURN NEW; END $$;
CREATE FUNCTION pt_wr0() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN UPDATE pt_audit SET id = id + 1 WHERE false; RETURN NEW; END $$;
CREATE TABLE pt_b2 (id int);
CREATE TRIGGER t_wr BEFORE INSERT ON pt_b FOR EACH ROW EXECUTE FUNCTION pt_wr();
CREATE TRIGGER t_wr0 BEFORE INSERT ON pt_b2 FOR EACH ROW EXECUTE FUNCTION pt_wr0();
BEGIN;
INSERT INTO pt_b SELECT g FROM generate_series(1, 3) g;
INSERT INTO pt_b2 SELECT g FROM generate_series(1, 3) g;
SELECT op, count(*) FROM pt_audit GROUP BY op;
COMMIT;
SELECT pj_expect('pt_wr()', 'declined:trigger:dml'), pj_expect('pt_wr0()', 'declined:trigger:dml') \gset

-- TG_OP is not assigned; REFERENCING: the definition decides, at the first
-- call, and at every entry of a function that compiled before REPLACE added it
CREATE TABLE pt_c (id int);
CREATE TABLE pt_e (id int);
CREATE TABLE pt_f (id int);
CREATE FUNCTION pt_set() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN TG_OP := 'x'; RETURN NEW; END $$;
CREATE FUNCTION pt_ref() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% %', TG_OP, TG_LEVEL; RETURN NULL; END $$;
CREATE TRIGGER t_set BEFORE INSERT ON pt_c FOR EACH ROW EXECUTE FUNCTION pt_set();
CREATE TRIGGER t_ref1 AFTER INSERT ON pt_e REFERENCING NEW TABLE AS nt FOR EACH STATEMENT EXECUTE FUNCTION pt_ref();
BEGIN;
INSERT INTO pt_c SELECT g FROM generate_series(1, 3) g;
SELECT pt_w('INSERT INTO pt_e VALUES (1)');
COMMIT;
SELECT pj_expect('pt_set()', 'declined:datum:record'), pj_expect('pt_ref()', 'declined:trigger:transition table') \gset
CREATE FUNCTION pt_ref2() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% %', TG_OP, TG_LEVEL; RETURN NULL; END $$;
CREATE TRIGGER t_ref2 AFTER INSERT ON pt_f FOR EACH STATEMENT EXECUTE FUNCTION pt_ref2();
SELECT pt_w('INSERT INTO pt_f VALUES (1)');
SELECT pj_expect('pt_ref2()', 'compiled') \gset
CREATE OR REPLACE TRIGGER t_ref2 AFTER INSERT ON pt_f REFERENCING NEW TABLE AS nt FOR EACH STATEMENT EXECUTE FUNCTION pt_ref2();
SELECT pt_w('INSERT INTO pt_f VALUES (2)');
SELECT pj_expect('pt_ref2()', 'interpreted:transition table') \gset

-- ALTER TABLE between calls: the field is found by name again
CREATE TABLE pt_al (id int, a int);
CREATE FUNCTION pt_alt() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% %', NEW.id, NEW.a; RETURN NEW; END $$;
CREATE TRIGGER t_alt BEFORE INSERT ON pt_al FOR EACH ROW EXECUTE FUNCTION pt_alt();
BEGIN;
INSERT INTO pt_al SELECT g, g FROM generate_series(1, 3) g;
ALTER TABLE pt_al ADD COLUMN z text DEFAULT 'z';
INSERT INTO pt_al SELECT g, g FROM generate_series(4, 6) g;
SELECT pj_expect('pt_alt()', 'compiled') \gset
ALTER TABLE pt_al DROP COLUMN id;
SELECT pt_try('INSERT INTO pt_al SELECT g FROM generate_series(7, 9) g');
ROLLBACK;

-- a partitioned table: a trigger and so an entry for each partition; two
-- tables with one function: two entries
CREATE TABLE pt_p (id int, a int) PARTITION BY LIST ((id % 3));
CREATE TABLE pt_p0 PARTITION OF pt_p FOR VALUES IN (0);
CREATE TABLE pt_p1 PARTITION OF pt_p FOR VALUES IN (1);
CREATE TABLE pt_p2 PARTITION OF pt_p FOR VALUES IN (2);
CREATE TABLE pt_q1 (id int, a int);
CREATE TABLE pt_q2 (id int, a int);
CREATE FUNCTION pt_part() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE '% % %', TG_TABLE_NAME, NEW.id, NEW.a; RETURN NEW; END $$;
CREATE TRIGGER t_p BEFORE INSERT ON pt_p FOR EACH ROW EXECUTE FUNCTION pt_part();
CREATE TRIGGER t_q1 BEFORE INSERT ON pt_q1 FOR EACH ROW EXECUTE FUNCTION pt_part();
CREATE TRIGGER t_q2 BEFORE INSERT ON pt_q2 FOR EACH ROW EXECUTE FUNCTION pt_part();
BEGIN;
INSERT INTO pt_p SELECT g, g FROM generate_series(1, 9) g;
INSERT INTO pt_q1 SELECT g, g FROM generate_series(1, 3) g;
INSERT INTO pt_q2 SELECT g, g FROM generate_series(1, 3) g;
COMMIT;
SELECT pt_entries('pt_part()', 'compiled', 5, 5) \gset

-- the trigger of a row that the trigger itself writes, through a STABLE
-- function that calls one that writes, three levels deep, each reading its
-- own NEW after the inner ones returned
CREATE TABLE pt_nest (id int);
CREATE FUNCTION pt_wr_nest(i int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN IF i < 3 THEN INSERT INTO pt_nest VALUES (i + 1); END IF; RETURN i; END $$;
CREATE FUNCTION pt_ins(i int) RETURNS int LANGUAGE plpgsql STABLE AS $$
BEGIN RETURN pt_wr_nest(i); END $$;
CREATE FUNCTION pt_nst() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN PERFORM pt_ins(NEW.id) FROM generate_series(1, 1); RAISE NOTICE 'in % %', NEW.id, TG_OP; RETURN NEW; END $$;
CREATE TRIGGER t_nst AFTER INSERT ON pt_nest FOR EACH ROW EXECUTE FUNCTION pt_nst();
BEGIN;
INSERT INTO pt_nest SELECT g FROM generate_series(4, 8) g;
INSERT INTO pt_nest VALUES (1);
SELECT count(*) FROM pt_nest;
COMMIT;
SELECT pt_entries('pt_nst()', 'compiled', 1) \gset

-- a constraint trigger, called at COMMIT
CREATE TABLE pt_k (id int);
CREATE FUNCTION pt_con() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN RAISE NOTICE 'con % %', NEW.id, TG_OP; RETURN NULL; END $$;
CREATE CONSTRAINT TRIGGER t_con AFTER INSERT ON pt_k DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION pt_con();
BEGIN;
INSERT INTO pt_k SELECT g FROM generate_series(1, 3) g;
INSERT INTO pt_k SELECT g FROM generate_series(4, 6) g;
COMMIT;
SELECT pt_entries('pt_con()', 'compiled', 1) \gset
