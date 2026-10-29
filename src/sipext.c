/**
 * @file sipext.c SIP extensions
 *
 * Copyright (C) 2026 Christian Spielberger
 */
#include <re.h>
#include <baresip.h>
#include "core.h"


static bool sipext_return_first(struct le *le, void *arg)
{
	struct sipext *ext = le->data;
	struct sipext *lookup = arg;

	if (!str_casecmp(ext->header, lookup->header) &&
	    !str_casecmp(ext->name, lookup->name)) {
		return true;
	}

	return false;
}


struct sipext_list_arg {
	const char *header;
	list_apply_h *ah;
	void *arg;
};


struct sipext_print_arg {
	struct re_printf *pf;
	int count;
	int err;
};


static void destructor(void *arg)
{
	struct sipext *ext = arg;
	hash_unlink(&ext->le);
}


static bool sipext_list_handler(struct le *le, void *arg)
{
	struct sipext *ext = le->data;
	struct sipext_list_arg *la = arg;
	if (!la->ah)
		return false;

	if (!str_isset(la->header) || !str_casecmp(ext->header, la->header))
		la->ah(le, la->arg);

	return false;
}


static bool sipext_remove_handler(struct le *le, void *arg)
{
	struct sipext *ext = le->data;
	struct sipext *lookup = arg;

	bool del = true;
	del &= !lookup->header ||
		!str_casecmp(ext->header, lookup->header);
	del &= !lookup->name ||
		!str_casecmp(ext->name, lookup->name);

	if (del)
		mem_deref(ext);

	return false;
}


static bool sipext_print_handler(struct le *le, void *arg)
{
	struct sipext *ext = le->data;
	struct sipext_print_arg *epa = arg;

	if (!epa->count++)
		epa->err |= re_hprintf(epa->pf, "%s: ", ext->header);
	else
		epa->err |= re_hprintf(epa->pf, ", ");

	epa->err |= re_hprintf(epa->pf, "%s", ext->name);

	if (!le->next)
		epa->err |= re_hprintf(epa->pf, "\r\n");

	return epa->err ? true : false;
}


static bool sipext_transfer_handler(struct le *le, void *arg)
{
	struct sipext *ext = le->data;
	struct hash *h = arg;

	if (ext->keep)
		return false;

	sipext_add(h, ext->header, ext->name, false);
	mem_deref(ext);

	return false;
}


int sipext_add(struct hash *h, const char *header, const char *name, bool keep)
{
	if (!h || !header || !name)
		return EINVAL;

	struct sipext lookup = { .header = header, .name = name };
	struct le *le = hash_lookup(h, hash_joaat_str(name),
				    sipext_return_first, &lookup);
	if (le) {
		struct sipext *found = le->data;
		found->keep |= keep;
		return 0;
	}

	struct sipext *ext;
	ext = mem_zalloc(sizeof(*ext), destructor);
	if (!ext)
		return ENOMEM;

	ext->header = header;
	ext->name = name;
	ext->keep   = keep;
	hash_append(h, hash_joaat_str(header), &ext->le, ext);

	return 0;
}


void sipext_remove(struct hash *h, const char *header, const char *name)
{
	if (!h)
		return;

	struct sipext lookup = { .header = header, .name = name };
	hash_lookup(h, hash_joaat_str(name), sipext_remove_handler, &lookup);
}


void sipext_apply(const struct hash *h, const char *header, list_apply_h *ah,
		  void *arg)
{
	if (!h || !ah)
		return;

	struct sipext_list_arg la = { .header = header, .ah = ah, .arg = arg};
	hash_apply(h, sipext_list_handler, &la);
}


int sipext_print(struct re_printf *pf, const struct hash *h,
		  const char *header)
{
	struct sipext_print_arg arg = { .pf = pf };
	sipext_apply(h, header, sipext_print_handler, &arg);
	return arg.err;
}


/**
 * Moves SIP extensions with not `keep` set from hash table \p hsrc to \p htar
 *
 * @param htar  Hashmap table to copy/move extensions to
 * @param hsrc  Hashmap table to copy/move extensions from
 * @return 0 if success, otherwise errorcode
 */
int sipext_transfer(struct hash *htar, struct hash *hsrc)
{
	if (!htar || !hsrc)
		return EINVAL;

	hash_apply(hsrc, sipext_transfer_handler, htar);
	return 0;
}


bool sipext_supported(const struct hash *h, const struct pl *name)
{
	if (!h || !name)
		return 0;

	char *str;
	pl_strdup(&str, name);
	struct sipext lookup = { .header = "Supported", .name = str};
	struct le *le = hash_lookup(h, hash_joaat_pl(name),
				    sipext_return_first, &lookup);
	mem_deref(str);
	return le != NULL;
}
