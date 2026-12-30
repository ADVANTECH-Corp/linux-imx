// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

static char *dt_enable_list;
static char *dt_disable_list;

static int __init dt_enable_setup(char *str)
{
    dt_enable_list = str;
    return 0;
}
early_param("dt_enable", dt_enable_setup);

static int __init dt_disable_setup(char *str)
{
    dt_disable_list = str;
    return 0;
}
early_param("dt_disable", dt_disable_setup);

static struct device_node *dt_find_node(const char *name)
{
    struct device_node *np;

    if (name[0] == '/') {
        np = of_find_node_by_path(name);
        if (np)
            return np;
    }

    return of_find_node_by_name(NULL, name);
}

static int dt_set_status(const char *list, const char *status)
{
    char *buf, *p, *node;
    struct device_node *np;
    struct property *prop;
    char *val;

    if (!list || !list[0])
        return 0;

    buf = kstrdup(list, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    p = buf;
    while ((node = strsep(&p, ",")) != NULL) {
        if (!node[0])
            continue;

        np = dt_find_node(node);
        if (!np) {
            pr_warn("dt_node_status: node '%s' not found\n", node);
            continue;
        }

        prop = of_find_property(np, "status", NULL);
        if (!prop) {
            pr_info("dt_node_status: '%s' has no status prop, skip\n", node);
            continue;
        }

        val = kstrdup(status, GFP_KERNEL);
        if (!val)
            continue;

        prop->value = val;
        prop->length = strlen(status) + 1;
        pr_info("dt_node_status: '%s' -> %s\n", node, status);
    }

    kfree(buf);
    return 0;
}

static int __init dt_node_status_init(void)
{
    dt_set_status(dt_disable_list, "disabled");
    dt_set_status(dt_enable_list, "okay");
    return 0;
}
early_initcall(dt_node_status_init);
