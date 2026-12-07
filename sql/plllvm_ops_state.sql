--
-- plllvm_ops_state: the operators are the server's own, inlined from the
-- bitcode unless the variant asks for none, so that a variant of make
-- installcheck-ops cannot test the wrong state by mistake
--
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;

SELECT CASE WHEN current_setting('plllvm.backend_bc_path') = 'none'
            THEN backend_bc LIKE 'none:%'
            ELSE backend_bc ~ '^plllvm: (\d+)/\1 operators' END AS state_ok
  FROM plllvm_session_info();
