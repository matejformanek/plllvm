/*
 * A PL/pgSQL plugin that counts func_beg and func_end, for
 * pj_cmodule_pins.sh.  It chains the plugin that was in the slot when the
 * module was loaded, as plpgsql_check does, or overwrites it, as pldebugger
 * does, if slot_probe.overwrite is on.  slot_probe('leave') empties the slot
 * again.
 */
#include "postgres.h"
#include "fmgr.h"
#include "plpgsql.h"
#include "utils/builtins.h"
#include "utils/guc.h"

PG_MODULE_MAGIC;

static PLpgSQL_plugin **slot;
static PLpgSQL_plugin *prev;
static int64 nbeg;
static int64 nend;

#define COUNT(name, counter, type) \
static void \
probe_##name(PLpgSQL_execstate *estate, type *arg) \
{ \
	counter++; \
	if (prev && prev->name) \
		prev->name(estate, arg); \
}

COUNT(func_beg, nbeg, PLpgSQL_function)
COUNT(func_end, nend, PLpgSQL_function)

static void
probe_func_setup(PLpgSQL_execstate *estate, PLpgSQL_function *func)
{
	if (prev && prev->func_setup)
		prev->func_setup(estate, func);
}

static PLpgSQL_plugin probe = {
	.func_setup = probe_func_setup,
	.func_beg = probe_func_beg,
	.func_end = probe_func_end
};

void		_PG_init(void);

void
_PG_init(void)
{
	const char *overwrite = GetConfigOption("slot_probe.overwrite", true, false);

	slot = (PLpgSQL_plugin **) find_rendezvous_variable("PLpgSQL_plugin");
	prev = overwrite && strcmp(overwrite, "on") == 0 ? NULL : *slot;
	*slot = &probe;
}

PG_FUNCTION_INFO_V1(slot_probe);

Datum
slot_probe(PG_FUNCTION_ARGS)
{
	const char *what = text_to_cstring(PG_GETARG_TEXT_PP(0));

	/* leave the slot, as a plugin that is switched off does */
	if (strcmp(what, "leave") == 0)
	{
		if (*slot == &probe)
			*slot = NULL;
		PG_RETURN_INT64(0);
	}

	PG_RETURN_INT64(strcmp(what, "beg") == 0 ? nbeg : nend);
}
