--
-- plllvm_ops_state: the session runs the operators the variant asks for, so
-- that a variant of make installcheck-ops cannot test the copies by mistake
--
-- true in every variant: the copies unless plllvm.ops says backend, then the
-- server's own bitcode, or its functions as they are when there is none
--
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;

SELECT CASE current_setting('plllvm.ops')
         WHEN 'backend' THEN
           CASE WHEN current_setting('plllvm.backend_bc_path') = 'none'
                THEN backend_bc LIKE 'none:%'
                ELSE backend_bc ~ '^plllvm: (\d+)/\1 operators' END
         ELSE backend_bc LIKE 'off:%'
       END AS state_ok
  FROM plllvm_session_info();
