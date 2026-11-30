/*-------------------------------------------------------------------------
 *
 * plllvm_pj_rc.c
 *
 *			  plpgsql_jit: records, kept and used by PL/pgSQL's own code in an
 *			  execution state of the activation level
 *
 * by Matěj Formánek 2026
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) A level has a stand-in for PL/pgSQL's execution state: copies of the
 *    datums as a call of the interpreter makes them, and the fields that the
 *    code of PL/pgSQL reads on the paths we give it to, which are func,
 *    ndatums, datums, datum_context, atomic, trigdata and evtrigdata.  Every
 *    other byte is poison in an assert build, so that a path that comes to
 *    read a pointer there faults.  The parser hooks read it through
 *    func->cur_estate while SPI analyses a statement (plllvm_pj_sql.c).
 *
 * 2) A record is the expanded record of the copy of its datum.  PL/pgSQL
 *    reads it with its own functions, which it gives to a plugin: ours
 *    (plllvm_plpgsql.c), which has the slot whenever compiled code runs.  A
 *    function's first call is the interpreter's, so they are there.
 *
 * 3) A parameter list of ours that names a datum of the stand-in has hooks
 *    (plllvm_pj_list_hook()).  In the executor a record and its fields get
 *    PL/pgSQL's own steps (list_param_compile()); the variables stay in
 *    the list.  A statement for SPI also reads them as it does in PL/pgSQL
 *    when the planner, or a copy of its list, asks (list_param_fetch()).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "executor/execExpr.h"
#include "plpgsql.h"
#include "utils/builtins.h"
#include "utils/expandedrecord.h"

#include "plllvm.h"
#include "plllvm_pj.h"

/*
 * The stand-in of a level, built on first use in a transaction.  The datums
 * are as copy_plpgsql_datums() makes them: variables and records are copies,
 * the rows and the fields of a record are the function's own.  The function's
 * variables and records must not be given out: PL/pgSQL would write into
 * them.
 */
PLpgSQL_execstate *
plllvm_pj_estate(PjLevel *lv, PjHarvest *h)
{
	PLpgSQL_function *func = h->func;
	PLpgSQL_execstate *estate;
	MemoryContext oldcxt;

	if (lv->estate != NULL)
		return lv->estate;

	oldcxt = MemoryContextSwitchTo(lv->cxt);
	estate = palloc_object(PLpgSQL_execstate);
#ifdef USE_ASSERT_CHECKING
	memset(estate, 0x7f, sizeof(PLpgSQL_execstate));
#else
	memset(estate, 0, sizeof(PLpgSQL_execstate));
#endif
	estate->func = func;
	estate->ndatums = func->ndatums;
	estate->datum_context = lv->datum_cxt;
	estate->atomic = true;
	estate->trigdata = NULL;
	estate->evtrigdata = NULL;
	estate->datums = palloc_array(PLpgSQL_datum *, func->ndatums);

	for (int i = 0; i < func->ndatums; i++)
	{
		PLpgSQL_datum *in = func->datums[i];
		PLpgSQL_datum *out;

		switch (in->dtype)
		{
			case PLPGSQL_DTYPE_VAR:
			case PLPGSQL_DTYPE_PROMISE:
				out = palloc(sizeof(PLpgSQL_var));
				memcpy(out, in, sizeof(PLpgSQL_var));
				break;
			case PLPGSQL_DTYPE_REC:
				out = palloc(sizeof(PLpgSQL_rec));
				memcpy(out, in, sizeof(PLpgSQL_rec));
				((PLpgSQL_rec *) out)->erh = NULL;
				break;
			default:
				out = in;
				break;
		}
		estate->datums[i] = out;
	}
	MemoryContextSwitchTo(oldcxt);
	lv->estate = estate;

	return estate;
}

/*
 * The memory of the level's datums is about to be reset: no record has a value
 * any more, as in a call that starts
 */
void
plllvm_pj_estate_reset(PjLevel *lv, const PjHarvest *h)
{
	if (lv->estate == NULL || !h->has_rec)
		return;
	for (int i = 0; i < lv->estate->ndatums; i++)
	{
		if (lv->estate->datums[i]->dtype == PLPGSQL_DTYPE_REC)
			((PLpgSQL_rec *) lv->estate->datums[i])->erh = NULL;
	}
}

/*
 * A datum whose value only the stand-in holds: a record or a field of one,
 * which PL/pgSQL's own functions read there, not from a slot.  The hooks of
 * our lists and the translator ask this and nothing else.  A promise datum, if
 * trigger functions come to be compiled, belongs here too, so that it reaches
 * paramFetch as well as paramCompile.
 */
bool
plllvm_pj_standin_datum(const PLpgSQL_datum *datum)
{
	return datum->dtype == PLPGSQL_DTYPE_REC ||
		datum->dtype == PLPGSQL_DTYPE_RECFIELD;
}

/*
 * paramCompile of a list with hooks: PL/pgSQL's own for a datum of the
 * stand-in, and the step that execExpr.c makes without a hook for the rest
 */
static void
list_param_compile(ParamListInfo params, Param *param, ExprState *state,
				   Datum *resv, bool *resnull)
{
	PLpgSQL_execstate *estate = params->paramFetchArg;
	ExprEvalStep scratch = {0};
	int			dno = param->paramid - 1;

	/* the read/write twins of the variables come after the datums */
	if (dno < estate->ndatums &&
		plllvm_pj_standin_datum(estate->datums[dno]))
	{
		plllvm_pj_stock_compile() (params, param, state, resv, resnull);
		return;
	}

	scratch.opcode = EEOP_PARAM_EXTERN;
	scratch.resvalue = resv;
	scratch.resnull = resnull;
	scratch.d.param.paramid = param->paramid;
	scratch.d.param.paramtype = param->paramtype;
	ExprEvalPushStep(state, &scratch);
}

/*
 * paramFetch of the list of a statement for SPI with hooks.  For a datum of the
 * stand-in it is PL/pgSQL's own: the planner learns nothing of a field that the
 * record lacks, and the executor, or the copy of the list that a portal is
 * opened with, raises.  Every other parameter is the one in the list, where the
 * compiled code has put it: the variables of the stand-in hold nothing.
 */
static ParamExternData *
list_param_fetch(ParamListInfo params, int paramid, bool speculative,
				 ParamExternData *prm)
{
	PLpgSQL_execstate *estate = params->paramFetchArg;

	Assert(paramid > 0 && paramid <= estate->ndatums);

	if (plllvm_pj_standin_datum(estate->datums[paramid - 1]))
		return plllvm_pj_stock_fetch() (params, paramid, speculative, prm);

	return &params->params[paramid - 1];
}

/*
 * The hooks of a parameter list that names a datum of the stand-in: the list of
 * a level, for the trees the executor evaluates, with expr NULL, or the list of
 * the statement expr for SPI, which is also planned and copied.  PL/pgSQL's
 * hooks take the stand-in from paramFetchArg and the statement from
 * parserSetupArg.  Nothing is to parse with the list's own parserSetup, which
 * would take parserSetupArg for the list.
 */
void
plllvm_pj_list_hook(ParamListInfo li, PLpgSQL_execstate *estate,
					PLpgSQL_expr *expr)
{
	li->paramCompile = list_param_compile;
	li->paramFetchArg = estate;
	li->parserSetup = NULL;
	li->parserSetupArg = expr;
	if (expr != NULL)
		li->paramFetch = list_param_fetch;
}

/*
 * A record, or a field of one, read by exec_eval_datum() on the stand-in: its
 * errors, and its cache of where the field is.  The null flag goes to the
 * context.  expected is the type the plan has for it, or InvalidOid; the check
 * is the one of plpgsql_param_eval_recfield().
 */
Datum
plllvm_pj_datum(PjCtx *ctx, int32 dno, Oid expected)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	Oid			typeid;
	int32		typmod;
	Datum		value;
	bool		isnull;

	plllvm_pj_plugin()->eval_datum(lv->estate, lv->estate->datums[dno],
								   &typeid, &typmod, &value, &isnull);

	if (expected != InvalidOid && typeid != expected)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("type of parameter %d (%s) does not match that when preparing the plan (%s)",
						dno + 1,
						format_type_be(typeid),
						format_type_be(expected))));

	ctx->isnull = isnull;
	return value;
}

/*
 * The start of a block for a record without a default: the NULL that
 * exec_stmt_block() assigns to it, by exec_assign_value()
 */
void
plllvm_pj_rec_init(PjCtx *ctx, int32 dno)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	PLpgSQL_rec *rec = (PLpgSQL_rec *) lv->estate->datums[dno];

	plllvm_pj_plugin()->assign_value(lv->estate, (PLpgSQL_datum *) rec,
									 (Datum) 0, true, rec->rectypeid, -1);
}

/*
 * A row of a query into a record declared record, as exec_for_query() and,
 * under it, exec_move_row() assign it: tup is NULL for the row of NULLs of a
 * query with no rows.  The record keeps its expanded record while that is the
 * one made for the row before, which *prev_id tells; a caller with a single
 * row passes NULL.
 */
void
plllvm_pj_rec_store(PjCtx *ctx, int dno, HeapTuple tup, TupleDesc desc,
					uint64 *prev_id)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	PLpgSQL_rec *rec = (PLpgSQL_rec *) lv->estate->datums[dno];
	ExpandedRecordHeader *erh;

	if (tup != NULL && prev_id != NULL && rec->erh != NULL &&
		rec->erh->er_tupdesc_id == *prev_id)
	{
		expanded_record_set_tuple(rec->erh, tup, true, false);
		return;
	}

	erh = make_expanded_record_from_tupdesc(desc, lv->datum_cxt);
	if (tup == NULL)
		deconstruct_expanded_record(erh);
	else
		expanded_record_set_tuple(erh, tup, true, false);
	if (rec->erh != NULL)
		DeleteExpandedObject(ExpandedRecordGetDatum(rec->erh));
	rec->erh = erh;
	if (prev_id != NULL)
		*prev_id = erh->er_tupdesc_id;
}
