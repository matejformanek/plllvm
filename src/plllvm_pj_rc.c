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
 *    (plllvm_plpgsql.c), which has the slot at the first func_setup that
 *    teaches it; a call before that is left to PL/pgSQL
 *    (plllvm_plpgsql_foreign_plugin()), so they are there.
 *
 * 3) A parameter list of ours that names a datum of the stand-in has hooks
 *    (plllvm_pj_list_hook()).  In the executor a record and its fields get
 *    PL/pgSQL's own steps (list_param_compile()); the variables stay in
 *    the list.  A statement for SPI also reads them as it does in PL/pgSQL
 *    when the planner, or a copy of its list, asks (list_param_fetch()).
 *
 * 4) A trigger function gets NEW and OLD, and its exit, here: the entry and
 *    the exit of plpgsql_exec_trigger() written again over the stand-in
 *    (tools/pl-drift lists it), and what is left of that function is not
 *    needed.  The estate setup and the copies of the datums are the
 *    stand-in's.  SPI_register_trigger_data() registers transition tables
 *    only, and a trigger that has one is the interpreter's
 *    (plllvm_pj_trig_reason()).  A promise (TG_OP and the others) is a datum
 *    of the stand-in: PL/pgSQL fills it when it is first read, from
 *    estate->trigdata, which every entry sets, and every call starts with
 *    the promises as the function has them.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/tupconvert.h"
#include "commands/trigger.h"
#include "executor/execExpr.h"
#include "plpgsql.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/expandedrecord.h"
#include "utils/rel.h"
#include "utils/typcache.h"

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
#ifdef USE_ASSERT_CHECKING

				/*
				 * The value of a variable is in the compiled code's slot,
				 * never here: a path of PL/pgSQL that reads it is detected by
				 * a value that is none
				 */
				if (in->dtype == PLPGSQL_DTYPE_VAR)
				{
					((PLpgSQL_var *) out)->value = (Datum) 0x7f7f7f7f7f7f7f7f;
					((PLpgSQL_var *) out)->isnull = false;
				}
#endif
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
 * any more, and no promise is filled, as in a call that starts
 */
void
plllvm_pj_estate_reset(PjLevel *lv, const PjHarvest *h)
{
	if (lv->estate == NULL || !h->has_rec)
		return;
	for (int i = 0; i < lv->estate->ndatums; i++)
	{
		PLpgSQL_datum *datum = lv->estate->datums[i];

		if (datum->dtype == PLPGSQL_DTYPE_REC)
			((PLpgSQL_rec *) datum)->erh = NULL;
		else if (datum->dtype == PLPGSQL_DTYPE_PROMISE)
			memcpy(datum, h->func->datums[i], sizeof(PLpgSQL_var));
	}
}

/*
 * A datum whose value only the stand-in holds: a record or a field of one,
 * which PL/pgSQL's own functions read there, not from a slot.  The hooks of
 * our lists and the translator ask this and nothing else.  A promise is one
 * too: PL/pgSQL fills it when it is read, and it has no slot of ours, so it
 * reaches paramFetch as well as paramCompile.
 */
bool
plllvm_pj_standin_datum(const PLpgSQL_datum *datum)
{
	return datum->dtype == PLPGSQL_DTYPE_REC ||
		datum->dtype == PLPGSQL_DTYPE_RECFIELD ||
		datum->dtype == PLPGSQL_DTYPE_PROMISE;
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
 * A record, a field of one or a promise, read by exec_eval_datum() on the
 * stand-in: its errors, and its cache of where the field is.  The null flag goes to the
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
 * The assignment of a value to a field of a record declared record, as
 * exec_assign_value() makes it.  The stand-in has no cast cache, so the value
 * goes to the type of the field here (plllvm_pj_convert(), which builds the
 * cast as get_cast_hashentry() does, domain checks included), and the
 * assignment then has a value of the type of the field.  The field is looked
 * up by the evaluation of its datum, which raises where the record has none.
 *
 * A cast that may run a user's code (a domain whose column type changed after
 * the translation) is not run by code that may still give the call back: a
 * restart would run it again.  The call goes to the interpreter before it,
 * the answer 1, and the function is translated again without restarts.
 */
int32
plllvm_pj_rec_setfield(PjCtx *ctx, int32 dno, Datum value, bool isnull,
					   Oid vtype, int32 vtypmod)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	PLpgSQL_datum *field = lv->estate->datums[dno];
	Oid			ftype;
	int32		ftypmod;
	Datum		old;
	bool		oldnull;

	plllvm_pj_plugin()->eval_datum(lv->estate, field, &ftype, &ftypmod, &old,
								   &oldnull);
	if (ctx->variant->restartable &&
		plllvm_pj_convert_user(vtype, vtypmod, ftype, ftypmod))
	{
		ctx->no_restart = true;
		return 1;
	}
	value = plllvm_pj_convert(ctx, value, &isnull, vtype, vtypmod, ftype,
							  ftypmod);
	plllvm_pj_plugin()->assign_value(lv->estate, field, value, isnull, ftype,
									 ftypmod);
	return 0;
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

/*
 * Why a trigger is the interpreter's, or NULL.  Its definition tells, not its
 * tuplestores: CREATE OR REPLACE TRIGGER keeps the OID, and so the function,
 * and may add REFERENCING.
 */
const char *
plllvm_pj_trig_reason(const Trigger *trigger)
{
	if (trigger->tgoldtable != NULL || trigger->tgnewtable != NULL)
		return "transition table";
	return NULL;
}

/*
 * The start of plpgsql_exec_trigger(), on the stand-in: NEW and OLD, as the
 * interpreter puts the tuples of the event into them.  Both are built even
 * where only one has a value, so that a reference to the other reads NULL.
 * The tuples are not copied (expanded_record_set_tuple() with copy false), so
 * that an unchanged NEW is the tuple it came as; rec_store() would copy.
 * Not written again: the estate and its datums (the stand-in), the
 * registration of transition tables, FOUND (a slot of the code) and the
 * plugin's func_beg (no other plugin is in the slot).
 */
void
plllvm_pj_trig_enter(PjCtx *ctx, FunctionCallInfo fcinfo)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	PLpgSQL_function *func = ctx->harvest->func;
	PLpgSQL_execstate *estate = lv->estate;
	TriggerData *trigdata = (TriggerData *) fcinfo->context;
	TupleDesc	tupdesc = RelationGetDescr(trigdata->tg_relation);
	PLpgSQL_rec *rec_new = (PLpgSQL_rec *) estate->datums[func->new_varno];
	PLpgSQL_rec *rec_old = (PLpgSQL_rec *) estate->datums[func->old_varno];

	estate->trigdata = trigdata;

	rec_new->erh = make_expanded_record_from_tupdesc(tupdesc, lv->datum_cxt);
	rec_old->erh = make_expanded_record_from_exprecord(rec_new->erh,
													   lv->datum_cxt);

	if (!TRIGGER_FIRED_FOR_ROW(trigdata->tg_event))
	{
		/* a statement trigger has no row */
	}
	else if (TRIGGER_FIRED_BY_INSERT(trigdata->tg_event))
		expanded_record_set_tuple(rec_new->erh, trigdata->tg_trigtuple,
								  false, false);
	else if (TRIGGER_FIRED_BY_UPDATE(trigdata->tg_event))
	{
		expanded_record_set_tuple(rec_new->erh, trigdata->tg_newtuple,
								  false, false);
		expanded_record_set_tuple(rec_old->erh, trigdata->tg_trigtuple,
								  false, false);

		/* stored generated columns are not computed before the row is stored */
		if (tupdesc->constr && tupdesc->constr->has_generated_stored &&
			TRIGGER_FIRED_BEFORE(trigdata->tg_event))
		{
			for (int i = 0; i < tupdesc->natts; i++)
				if (TupleDescAttr(tupdesc, i)->attgenerated == ATTRIBUTE_GENERATED_STORED)
					expanded_record_set_field_internal(rec_new->erh, i + 1,
													   (Datum) 0, true,
													   false, false);
		}
	}
	else if (TRIGGER_FIRED_BY_DELETE(trigdata->tg_event))
		expanded_record_set_tuple(rec_old->erh, trigdata->tg_trigtuple,
								  false, false);
	else
		elog(ERROR, "unrecognized trigger action: not INSERT, DELETE, or UPDATE");
}

/*
 * The result of a trigger function: the exit of plpgsql_exec_trigger() as
 * far as the tuple goes.  A row that came in as NEW or OLD, and was not
 * changed, is returned as it is; any other result is formed in the memory
 * of the level, and the handler copies it out.  A NULL, and the result of a
 * statement trigger, which PL/pgSQL ignores, is no tuple.  isnull is the
 * argument of the value, since the flag of the context is that of the last
 * evaluation, which the closing of a loop's portals overwrites.
 */
Datum
plllvm_pj_trig_ret(PjCtx *ctx, FunctionCallInfo fcinfo, Datum value,
				   bool isnull)
{
	TriggerData *trigdata = (TriggerData *) fcinfo->context;
	TupleDesc	reldesc = RelationGetDescr(trigdata->tg_relation);
	MemoryContext oldcxt;
	TupleDesc	retdesc;
	TupleConversionMap *tupmap;
	HeapTuple	rettup;

	if (isnull || !TRIGGER_FIRED_FOR_ROW(trigdata->tg_event))
		return (Datum) 0;

	oldcxt = MemoryContextSwitchTo(ctx->lv->datum_cxt);

	if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(value)))
	{
		ExpandedRecordHeader *erh = (ExpandedRecordHeader *) DatumGetEOHP(value);

		Assert(erh->er_magic == ER_MAGIC);
		rettup = expanded_record_get_tuple(erh);
		Assert(rettup);
		retdesc = expanded_record_get_tupdesc(erh);

		if (retdesc != reldesc)
		{
			tupmap = convert_tuples_by_position(retdesc, reldesc,
												gettext_noop("returned row structure does not match the structure of the triggering table"));
			if (tupmap)
				rettup = execute_attr_map_tuple(rettup, tupmap);
		}
	}
	else
	{
		/* a composite datum: the header of the tuple is ours, not to return */
		HeapTupleData tmptup;
		HeapTupleHeader td = DatumGetHeapTupleHeader(value);

		tmptup.t_len = HeapTupleHeaderGetDatumLength(td);
		ItemPointerSetInvalid(&(tmptup.t_self));
		tmptup.t_tableOid = InvalidOid;
		tmptup.t_data = td;
		retdesc = lookup_rowtype_tupdesc(HeapTupleHeaderGetTypeId(td),
										 HeapTupleHeaderGetTypMod(td));
		tupmap = convert_tuples_by_position(retdesc, reldesc,
											gettext_noop("returned row structure does not match the structure of the triggering table"));
		rettup = tupmap ? execute_attr_map_tuple(&tmptup, tupmap) :
			heap_copytuple(&tmptup);
		ReleaseTupleDesc(retdesc);
	}

	MemoryContextSwitchTo(oldcxt);
	return PointerGetDatum(rettup);
}

/*
 * What a trigger event decides: the values that PL/pgSQL gives TG_OP, TG_WHEN
 * and TG_LEVEL, read by its own functions on a stand-in of its own that holds
 * this call's TriggerData, and the datums that hold them.  The values are
 * copied into the current memory context.
 */
void
plllvm_pj_trig_fold(PLpgSQL_function *func, TriggerData *td, PjFold *fold)
{
	static const PLpgSQL_promise_type kinds[3] = {PLPGSQL_PROMISE_TG_OP,
	PLPGSQL_PROMISE_TG_WHEN, PLPGSQL_PROMISE_TG_LEVEL};
	MemoryContext oldcxt = CurrentMemoryContext;
	PjLevel		lv = {0};
	PjHarvest	h = {0};
	PLpgSQL_execstate *estate;

	lv.cxt = AllocSetContextCreate(oldcxt, "plllvm - pj event",
								   ALLOCSET_SMALL_SIZES);
	lv.datum_cxt = lv.cxt;
	h.func = func;
	estate = plllvm_pj_estate(&lv, &h);
	estate->trigdata = td;

	for (int k = 0; k < 3; k++)
	{
		fold->dno[k] = -1;
		fold->val[k] = (Datum) 0;
		for (int dno = 0; dno < func->ndatums; dno++)
		{
			PLpgSQL_datum *datum = estate->datums[dno];
			Oid			typeid;
			int32		typmod;
			Datum		value;
			bool		isnull;

			if (datum->dtype != PLPGSQL_DTYPE_PROMISE ||
				((PLpgSQL_var *) datum)->promise != kinds[k])
				continue;
			plllvm_pj_plugin()->eval_datum(estate, datum, &typeid, &typmod,
										   &value, &isnull);
			fold->dno[k] = dno;
			fold->val[k] = datumCopy(value, false, -1);
			break;
		}
	}
	MemoryContextDelete(lv.cxt);
}
