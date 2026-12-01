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

CREATE FUNCTION pe_w(q text, n int DEFAULT 3) RETURNS void LANGUAGE plpgsql AS $$
BEGIN FOR i IN 1..n LOOP EXECUTE q; END LOOP; END $$;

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
BEGIN;
INSERT INTO pe_k SELECT g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_when()', 'compiled') \gset
CREATE OR REPLACE TRIGGER t_k AFTER INSERT ON pe_k FOR EACH ROW EXECUTE FUNCTION pe_when();
INSERT INTO pe_k SELECT g FROM generate_series(4, 6) g;
CREATE OR REPLACE TRIGGER t_k AFTER INSERT ON pe_k FOR EACH STATEMENT EXECUTE FUNCTION pe_when();
SELECT pe_w('INSERT INTO pe_k VALUES (7)', 4);
COMMIT;
SELECT pj_expect('pe_when()', 'compiled') \gset

-- a condition folds only through functions that are immutable and built in: a
-- setting is read at each call
CREATE TABLE pe_f (id int);
CREATE FUNCTION pe_fold() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_OP = 'INSERT' AND current_setting('pe.flag', true) = 'on' THEN RAISE NOTICE 'flagged %', NEW.id; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_f BEFORE INSERT ON pe_f FOR EACH ROW EXECUTE FUNCTION pe_fold();
BEGIN;
SET LOCAL pe.flag = 'on';
INSERT INTO pe_f SELECT g FROM generate_series(1, 3) g;
SET LOCAL pe.flag = 'off';
INSERT INTO pe_f SELECT g FROM generate_series(4, 6) g;
SET LOCAL pe.flag = 'on';
INSERT INTO pe_f SELECT g FROM generate_series(7, 8) g;
COMMIT;
SELECT pj_expect('pe_fold()', 'compiled') \gset

-- an arm that a call takes late: the entry looks again at its 1st, 2nd, 4th, 8th
-- waiting call, and compiles at the one that finds every expression planned:
-- both arms are taken by the 6th call, and the 8th waiting call is the 10th
CREATE TABLE pe_r (id int, a int);
CREATE FUNCTION pe_rare() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF NEW.a = 100 THEN RAISE NOTICE 'a %', NEW.id; END IF;
  IF NEW.a = 200 THEN RAISE NOTICE 'b %', NEW.id; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_r BEFORE INSERT ON pe_r FOR EACH ROW EXECUTE FUNCTION pe_rare();
BEGIN;
INSERT INTO pe_r SELECT g, CASE g WHEN 3 THEN 100 WHEN 6 THEN 200 ELSE g END FROM generate_series(1, 7) g;
SELECT pj_expect('pe_rare()', 'waiting') \gset
INSERT INTO pe_r SELECT g, g FROM generate_series(8, 10) g;
SELECT pj_expect('pe_rare()', 'compiled') \gset
COMMIT;

-- an arm that only another event takes: after the function is compiled for
-- INSERT, the first UPDATE leaves it waiting, and the entry looks again at
-- its 1st, 2nd and 4th call, not at a count that the earlier waiting ran up
CREATE TABLE pe_u (id int, a int);
CREATE FUNCTION pe_two() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF TG_OP = 'UPDATE' THEN
    IF NEW.a > OLD.a THEN RAISE NOTICE 'up %', NEW.id; ELSE RAISE NOTICE 'down %', NEW.id; END IF;
  ELSE
    IF NEW.a = 100 THEN RAISE NOTICE 'big %', NEW.id; END IF;
    RAISE NOTICE 'new %', NEW.id;
  END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_u BEFORE INSERT OR UPDATE ON pe_u FOR EACH ROW EXECUTE FUNCTION pe_two();
BEGIN;
INSERT INTO pe_u SELECT g, CASE g WHEN 9 THEN 100 ELSE g END FROM generate_series(1, 17) g;
SELECT pj_expect('pe_two()', 'compiled') \gset
UPDATE pe_u SET a = a + 1 WHERE id = 1;
SELECT pj_expect('pe_two()', 'waiting') \gset
UPDATE pe_u SET a = a - 1 WHERE id = 2;
UPDATE pe_u SET a = a - 1 WHERE id = 3;
SELECT pj_expect('pe_two()', 'interpreted:replan') \gset
UPDATE pe_u SET a = a + 1 WHERE id = 3;
SELECT pj_expect('pe_two()', 'compiled') \gset
COMMIT;

-- a condition is folded only when it is made of the event and constants: a
-- call that the row's values skip is never evaluated
CREATE TABLE pe_z (id int);
CREATE FUNCTION pe_raise() RETURNS trigger LANGUAGE :pj_lang AS $$
BEGIN
  IF NEW.id = 99 AND chr(length(TG_OP) - 6) = 'x' THEN RAISE NOTICE 'never'; END IF;
  RETURN NEW;
END $$;
CREATE TRIGGER t_z BEFORE INSERT ON pe_z FOR EACH ROW EXECUTE FUNCTION pe_raise();
BEGIN;
INSERT INTO pe_z SELECT g FROM generate_series(1, 3) g;
SELECT pj_expect('pe_raise()', 'compiled') \gset
INSERT INTO pe_z SELECT g FROM generate_series(4, 6) g;
COMMIT;
