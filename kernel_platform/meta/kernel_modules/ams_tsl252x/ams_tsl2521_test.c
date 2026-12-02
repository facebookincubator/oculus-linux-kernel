// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the TSL2521 suspend and resume callbacks.
 *
 * ams_tsl2521.c includes this file when CONFIG_SENSORS_TSL2521_KUNIT_TEST is set,
 * because the callbacks are static. The tests use a fake chip and do no I2C access.
 */

#include <kunit/test.h>

struct tsl2521_pm_test_ctx {
    struct i2c_client client;
    struct ams_chip chip;
    struct tsl2521_i2c_platform_data pdata;
};

static int tsl2521_pm_test_init(struct kunit *test)
{
    struct tsl2521_pm_test_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

    KUNIT_ASSERT_NOT_NULL(test, ctx);
    mutex_init(&ctx->chip.lock);
    ctx->chip.client = &ctx->client;
    ctx->chip.platform_data = &ctx->pdata;
    dev_set_drvdata(&ctx->client.dev, &ctx->chip);
    test->priv = ctx;
    return 0;
}

static void tsl2521_irq_while_suspended_is_deferred(struct kunit *test)
{
    struct tsl2521_pm_test_ctx *ctx = test->priv;

    ctx->chip.in_suspend = 1;

    KUNIT_EXPECT_EQ(test, tsl2521_irq(0, &ctx->chip), IRQ_NONE);
    KUNIT_EXPECT_EQ(test, ctx->chip.irq_pending, 1);
}

static void tsl2521_resume_ends_the_suspend_state(struct kunit *test)
{
    struct tsl2521_pm_test_ctx *ctx = test->priv;

    ctx->chip.in_suspend = 1;
    ctx->chip.irq_pending = 1;

    KUNIT_EXPECT_EQ(test, device_resume(&ctx->client.dev), 0);
    KUNIT_EXPECT_EQ(test, ctx->chip.in_suspend, 0);
    KUNIT_EXPECT_EQ(test, ctx->chip.irq_pending, 0);
}

static void tsl2521_resume_without_driver_data_does_nothing(struct kunit *test)
{
    struct tsl2521_pm_test_ctx *ctx = test->priv;

    dev_set_drvdata(&ctx->client.dev, NULL);

    KUNIT_EXPECT_EQ(test, device_resume(&ctx->client.dev), 0);
}

static struct kunit_case tsl2521_pm_test_cases[] = {
    KUNIT_CASE(tsl2521_irq_while_suspended_is_deferred),
    KUNIT_CASE(tsl2521_resume_ends_the_suspend_state),
    KUNIT_CASE(tsl2521_resume_without_driver_data_does_nothing),
    {}
};

static struct kunit_suite tsl2521_pm_test_suite = {
    .name = "tsl2521_pm",
    .init = tsl2521_pm_test_init,
    .test_cases = tsl2521_pm_test_cases,
};

kunit_test_suite(tsl2521_pm_test_suite);
