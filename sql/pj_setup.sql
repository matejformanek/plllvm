--
-- pj_setup: the helpers of the pj_ tests
--
-- Silent on success, and on stock PL/pgSQL (no plllvm.plpgsql_jit) they do
-- nothing, so a pj_ file has one expected output for plpgsql and plpgsql_jit.
-- Under debug_discard_caches every plan is stale and nothing compiled runs, so
-- they do nothing there either.
--

-- pj_expect: the last_path of fn must be path (plllvm_pj_status); with
-- plllvm.plpgsql_jit off, nothing may have run compiled.  EXECUTE, because
-- stock has no plllvm_pj_ functions.
CREATE FUNCTION pj_expect(fn regprocedure, path text) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
  got text;
  n int8;
BEGIN
  IF current_setting('plllvm.plpgsql_jit', true) IS NULL
     OR current_setting('debug_discard_caches')::int > 0 THEN
    RETURN;
  END IF;

  IF NOT current_setting('plllvm.plpgsql_jit')::bool THEN
    EXECUTE 'SELECT compiled_calls FROM plllvm_pj_stats()' INTO n;
    IF n <> 0 THEN
      RAISE EXCEPTION 'pj_expect(%): % compiled calls with plllvm.plpgsql_jit off', fn, n;
    END IF;
    RETURN;
  END IF;

  EXECUTE 'SELECT min(last_path) FROM plllvm_pj_status($1)' INTO got USING fn;
  IF got IS DISTINCT FROM path THEN
    RAISE EXCEPTION 'pj_expect(%): expected %, got %', fn, path, got;
  END IF;
END
$$;

-- pt_w runs q n times, in a call of its own; pt_try gives back the errors of
-- n runs of it, with their CONTEXT
CREATE FUNCTION pt_w(q text, n int DEFAULT 3) RETURNS void LANGUAGE plpgsql AS $$
BEGIN FOR i IN 1..n LOOP EXECUTE q; END LOOP; END $$;
CREATE FUNCTION pt_try(q text, n int DEFAULT 3) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text := ''; st text; m text; c text;
BEGIN
  FOR i IN 1..n LOOP
    BEGIN EXECUTE q;
    EXCEPTION WHEN others THEN
      GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, m = MESSAGE_TEXT, c = PG_EXCEPTION_CONTEXT;
      r := r || st || ' ' || m || ' / ' || replace(c, E'\n', ' / ') || E'\n';
    END;
  END LOOP; RETURN r;
END $$;

-- pj_variant: the variant of fn that the session's settings select does, or
-- does not, run expressions in the executor (boxed) and may be started again
-- by the interpreter (restartable).  Nothing on stock, with plllvm.plpgsql_jit
-- off, or under debug_discard_caches.
CREATE FUNCTION pj_variant(fn regprocedure, want_boxed bool,
                           want_restartable bool) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
  got_boxed bool;
  got_restartable bool;
BEGIN
  IF current_setting('plllvm.plpgsql_jit', true) IS NULL
     OR NOT current_setting('plllvm.plpgsql_jit')::bool
     OR current_setting('debug_discard_caches')::int > 0 THEN
    RETURN;
  END IF;

  EXECUTE 'SELECT boxed, restartable FROM plllvm_pj_status($1)'
    INTO got_boxed, got_restartable USING fn;
  IF got_boxed IS DISTINCT FROM want_boxed
     OR got_restartable IS DISTINCT FROM want_restartable THEN
    RAISE EXCEPTION 'pj_variant(%): expected boxed %, restartable %, got % and %',
      fn, want_boxed, want_restartable, got_boxed, got_restartable;
  END IF;
END
$$;

-- pj_mark and pj_delta: the change of the counters of plllvm_pj_stats()
-- since the last pj_mark; NULL asserts nothing.  The mark is a GUC, not a
-- temp table: the first temp table of a session changes its search_path,
-- and plans made before it are stale.
CREATE FUNCTION pj_mark() RETURNS void
LANGUAGE plpgsql AS $$
BEGIN
  IF current_setting('plllvm.plpgsql_jit', true) IS NULL
     OR current_setting('debug_discard_caches')::int > 0 THEN
    RETURN;
  END IF;
  EXECUTE $q$SELECT set_config('pj.mark', row_to_json(s)::text, false)
               FROM plllvm_pj_stats() s$q$;
END
$$;

CREATE FUNCTION pj_delta(compiled_calls int8, interpreted_calls int8,
                         boxed_evals int8, deopts int8, translations int8,
                         elem_slow int8 DEFAULT NULL,
                         sql_execs int8 DEFAULT NULL,
                         sql_stale int8 DEFAULT NULL,
                         sql_rewalks int8 DEFAULT NULL)
RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
  cur jsonb;
  mark jsonb;
  want record;
BEGIN
  IF current_setting('plllvm.plpgsql_jit', true) IS NULL
     OR current_setting('debug_discard_caches')::int > 0 THEN
    RETURN;
  END IF;

  mark := current_setting('pj.mark')::jsonb;
  EXECUTE 'SELECT row_to_json(s)::jsonb FROM plllvm_pj_stats() s' INTO cur;
  -- with plllvm.plpgsql_jit off, only that nothing compiled
  FOR want IN
    SELECT k, CASE WHEN current_setting('plllvm.plpgsql_jit')::bool THEN n
                   WHEN k IN ('compiled_calls', 'translations') THEN 0
              END AS n
      FROM (VALUES ('compiled_calls', compiled_calls),
                   ('interpreted_calls', interpreted_calls),
                   ('boxed_evals', boxed_evals),
                   ('deopts', deopts),
                   ('translations', translations),
                   ('elem_slow', elem_slow),
                   ('sql_execs', sql_execs),
                   ('sql_stale', sql_stale),
                   ('sql_rewalks', sql_rewalks)) v(k, n)
  LOOP
    CONTINUE WHEN want.n IS NULL;
    IF (cur->>want.k)::int8 - (mark->>want.k)::int8 <> want.n THEN
      RAISE EXCEPTION 'pj_delta: % changed by %, expected %', want.k,
        (cur->>want.k)::int8 - (mark->>want.k)::int8, want.n;
    END IF;
  END LOOP;
END
$$;
