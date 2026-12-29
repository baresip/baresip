/**
 * @file test/sipext.c  Baresip selftest -- SIP extensions
 *
 * Copyright (C) 2026 Christian Spielberger
 */
#include <re.h>
#include <baresip.h>
#include "test.h"
#include "../src/core.h"


static bool count_handler(struct le *le, void *arg)
{
	(void)le;
	int *n = arg;
	++(*n);
	return false;
}


static int test_sipext_basic(void)
{
	struct hash *h = NULL;
	int n;
	int err;

	/* NULL argument handling */
	err = sipext_add(NULL, "Supported", "100rel", false);
	ASSERT_EQ(EINVAL, err);

	err = hash_alloc(&h, 16);
	TEST_ERR(err);

	/* Add one extension */
	err = sipext_add(h, "Supported", "100rel", true);
	TEST_ERR(err);

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(1, n);

	/* Adding same extension again must not create a duplicate */
	err = sipext_add(h, "Supported", "100rel", false);
	TEST_ERR(err);

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(1, n);

	/* Different name -- must add a second entry */
	err = sipext_add(h, "Supported", "replaces", false);
	TEST_ERR(err);

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(2, n);

out:
	hash_flush(h);
	mem_deref(h);
	return err;
}


static int test_sipext_remove(void)
{
	struct hash *h = NULL;
	int n;
	int err;

	err = hash_alloc(&h, 16);
	TEST_ERR(err);

	err = sipext_add(h, "Supported", "100rel", false);
	TEST_ERR(err);

	err = sipext_add(h, "Supported", "replaces", false);
	TEST_ERR(err);

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(2, n);

	/* Remove one entry by name */
	sipext_remove(h, "Supported", "100rel");

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(1, n);

	/* Remove remaining entry */
	sipext_remove(h, "Supported", "replaces");

	n = 0;
	sipext_apply(h, NULL, count_handler, &n);
	ASSERT_EQ(0, n);

out:
	hash_flush(h);
	mem_deref(h);
	return err;
}


static int test_sipext_print(void)
{
	struct hash *h = NULL;
	char *str = NULL;
	int err;

	err = hash_alloc(&h, 16);
	TEST_ERR(err);

	/* Empty hash -- nothing printed */
	err = re_sdprintf(&str, "%H", sipext_print_supported, h);
	TEST_ERR(err);
	ASSERT_STREQ("", str);
	str = mem_deref(str);

	err = sipext_add(h, "Supported", "100rel", false);
	TEST_ERR(err);

	err = re_sdprintf(&str, "%H", sipext_print_supported, h);
	TEST_ERR(err);
	ASSERT_STREQ("Supported: 100rel\r\n", str);
	str = mem_deref(str);

	/* A non-Supported header must not appear in print_supported */
	err = sipext_add(h, "Require", "100rel", false);
	TEST_ERR(err);

	err = re_sdprintf(&str, "%H", sipext_print_supported, h);
	TEST_ERR(err);
	ASSERT_STREQ("Supported: 100rel\r\n", str);

out:
	mem_deref(str);
	hash_flush(h);
	mem_deref(h);
	return err;
}


static int test_sipext_supported(void)
{
	struct hash *h = NULL;
	int err;

	err = hash_alloc(&h, 16);
	TEST_ERR(err);

	err = sipext_add(h, "Supported", "100rel", false);
	TEST_ERR(err);

	struct pl pl_yes = PL("100rel");
	ASSERT_TRUE(sipext_supported(h, &pl_yes));

	struct pl pl_no = PL("replaces");
	ASSERT_TRUE(!sipext_supported(h, &pl_no));

	/* NULL handling */
	ASSERT_TRUE(!sipext_supported(NULL, &pl_yes));
	ASSERT_TRUE(!sipext_supported(h, NULL));

out:
	hash_flush(h);
	mem_deref(h);
	return err;
}


static int test_sipext_transfer(void)
{
	struct hash *hsrc = NULL;
	struct hash *hdst = NULL;
	int n;
	int err;

	err = hash_alloc(&hsrc, 16);
	err |= hash_alloc(&hdst, 16);
	TEST_ERR(err);

	/* keep=false -- will be transferred to hdst */
	err = sipext_add(hsrc, "Require", "100rel", false);
	TEST_ERR(err);

	/* keep=true -- must remain in hsrc after transfer */
	err = sipext_add(hsrc, "Supported", "timer", true);
	TEST_ERR(err);

	err = sipext_transfer(hdst, hsrc);
	TEST_ERR(err);

	/* Source keeps only the keep=true entry */
	n = 0;
	sipext_apply(hsrc, NULL, count_handler, &n);
	ASSERT_EQ(1, n);

	/* Destination receives the keep=false entry */
	n = 0;
	sipext_apply(hdst, NULL, count_handler, &n);
	ASSERT_EQ(1, n);

	/* NULL argument handling */
	ASSERT_EQ(EINVAL, sipext_transfer(NULL, hsrc));
	ASSERT_EQ(EINVAL, sipext_transfer(hdst, NULL));

out:
	hash_flush(hsrc);
	mem_deref(hsrc);
	hash_flush(hdst);
	mem_deref(hdst);
	return err;
}


int test_sipext(void)
{
	int err;

	err = test_sipext_basic();
	TEST_ERR(err);

	err = test_sipext_remove();
	TEST_ERR(err);

	err = test_sipext_print();
	TEST_ERR(err);

	err = test_sipext_supported();
	TEST_ERR(err);

	err = test_sipext_transfer();
	TEST_ERR(err);

out:
	return err;
}
