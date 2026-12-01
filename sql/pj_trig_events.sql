\set ECHO none
--
-- pj_trig_events: one variant of a trigger function per event
--
-- A function that branches on TG_OP, TG_WHEN or TG_LEVEL has arms that a
-- session of one event never takes.  Their expressions stay unplanned, which
-- would keep the function waiting for ever, so the arms that the event
-- excludes are not waited for.  A BEFORE trigger turned into an AFTER one, or a
-- row trigger into a statement trigger, by CREATE OR REPLACE TRIGGER keeps its
-- OID and its function.  Values and notices are stock's; rows that name a path
-- are silent on stock.
--
\getenv pj_lang PJ_LANG
\if :{?pj_lang}
\else
  \set pj_lang plpgsql
\endif
\pset format unaligned
\pset tuples_only on

-- a session of one event, and then of the others
CREATE TABLE pe_t (id int, a int);
CREATE FUNCTION pe_ev() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_OP = 'UPDATE' THEN RAISE NOTICE 'upd % -> %', OLD.a, NEW.a;
  ELSIF TG_OP = 'DELETE' THEN RAISE NOTICE 'del %', OLD.a; RETURN OLD;
  ELSE RAISE NOTICE 'ins %', NEW.a; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_ev BEFORE INSERT OR UPDATE OR DELETE ON pe_t FOR EACH ROW EXECUTE FUNCTION pe_ev();
\set ECHO all
BEGIN;
INSERT INTO pe_t SELECT g, g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_ev()', 'compiled') \gset
INSERT INTO pe_t SELECT g, g FROM generate_series(4, 5) g;
COMMIT;
BEGIN;
UPDATE pe_t SET a = a + 1;
SELECT pj_expect('pe_ev()', 'compiled') \gset
DELETE FROM pe_t WHERE id > 2;
SELECT pj_expect('pe_ev()', 'compiled') \gset
SELECT count(*) FROM pe_t;
COMMIT;

\set ECHO none
-- the key has the timing and the level as well as the operation: OR REPLACE
-- keeps the trigger and so the function, in one session
CREATE TABLE pe_k (id int);
CREATE FUNCTION pe_when() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_WHEN = 'BEFORE' THEN RAISE NOTICE 'before'; ELSE RAISE NOTICE 'after'; END IF;
  IF TG_LEVEL = 'ROW' THEN RAISE NOTICE 'row'; ELSE RAISE NOTICE 'statement'; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_k BEFORE INSERT ON pe_k FOR EACH ROW EXECUTE FUNCTION pe_when();
\set ECHO all
BEGIN;
INSERT INTO pe_k SELECT g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_when()', 'compiled') \gset
CREATE OR REPLACE TRIGGER t_k AFTER INSERT ON pe_k FOR EACH ROW EXECUTE FUNCTION pe_when();
INSERT INTO pe_k SELECT g FROM generate_series(4, 6) g;
CREATE OR REPLACE TRIGGER t_k AFTER INSERT ON pe_k FOR EACH STATEMENT EXECUTE FUNCTION pe_when();
SELECT pt_w('INSERT INTO pe_k VALUES (7)', 4);
COMMIT;
SELECT pj_expect('pe_when()', 'compiled') \gset

\set ECHO none
-- a condition folds only through functions that are immutable and built in: a
-- setting is read at each call
CREATE TABLE pe_f (id int);
CREATE FUNCTION pe_fold() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_OP = 'INSERT' AND current_setting('pe.flag', true) = 'on' THEN RAISE NOTICE 'flagged %', NEW.id; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_f BEFORE INSERT ON pe_f FOR EACH ROW EXECUTE FUNCTION pe_fold();
\set ECHO all
BEGIN;
SET LOCAL pe.flag = 'on';
INSERT INTO pe_f SELECT g FROM generate_series(1, 3) g;
SET LOCAL pe.flag = 'off';
INSERT INTO pe_f SELECT g FROM generate_series(4, 6) g;
SET LOCAL pe.flag = 'on';
INSERT INTO pe_f SELECT g FROM generate_series(7, 8) g;
COMMIT;
SELECT pj_expect('pe_fold()', 'compiled') \gset

\set ECHO none
-- an AND or OR is decided by an argument that ends its evaluation: the arm and
-- the ELSE that an INSERT excludes are not waited for
CREATE TABLE pe_a (id int, a int);
CREATE FUNCTION pe_and() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_OP = 'UPDATE' AND NEW.a IS DISTINCT FROM OLD.a THEN RAISE NOTICE 'changed %', NEW.id; END IF;
  IF TG_OP = 'INSERT' OR NEW.a > OLD.a THEN RAISE NOTICE 'up %', NEW.id; ELSE RAISE NOTICE 'down %', NEW.id; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_a BEFORE INSERT OR UPDATE ON pe_a FOR EACH ROW EXECUTE FUNCTION pe_and();
\set ECHO all
BEGIN;
INSERT INTO pe_a SELECT g, g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_and()', 'compiled') \gset
UPDATE pe_a SET a = a + id - 2;
COMMIT;

\set ECHO none
-- but only behind arguments that are decided too: one that raises, and a NULL,
-- after which the evaluation goes on, keep the condition
CREATE TABLE pe_o (a int);
CREATE FUNCTION pe_ord() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF 10 / (NEW.a - 2) > 100 AND TG_OP = 'UPDATE' THEN NULL; END IF;
  IF TG_OP IN ('x', NULL) AND 10 / (NEW.a - 3) > 100 THEN NULL; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_o BEFORE INSERT ON pe_o FOR EACH ROW EXECUTE FUNCTION pe_ord();
\set ECHO all
BEGIN;
INSERT INTO pe_o SELECT g FROM generate_series(4, 6) g;
SELECT pj_expect('pe_ord()', 'compiled') \gset
COMMIT;
-- one each: after an error the transaction's calls are interpreted
SELECT pt_try('INSERT INTO pe_o VALUES (2)', 1);
SELECT pt_try('INSERT INTO pe_o VALUES (3)', 1);

\set ECHO none
-- a condition is folded only when it is made of the event and constants: a
-- call that the row's values skip is never evaluated
CREATE TABLE pe_z (id int);
CREATE FUNCTION pe_raise() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF NEW.id = 99 AND chr(length(TG_OP) - 6) = 'x' THEN RAISE NOTICE 'never'; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_z BEFORE INSERT ON pe_z FOR EACH ROW EXECUTE FUNCTION pe_raise();
\set ECHO all
BEGIN;
INSERT INTO pe_z SELECT g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_raise()', 'compiled') \gset
INSERT INTO pe_z SELECT g FROM generate_series(4, 6) g;
COMMIT;
