/**
 * @file test/net.c  Baresip selftest -- networking
 *
 * Copyright (C) 2010 - 2016 Alfred E. Heggestad
 */
#include <string.h>
#include <re.h>
#include <baresip.h>
#include "test.h"


static struct config_net default_config = {
	.af = AF_INET
};


int test_network(void)
{
	struct network *net = NULL;
	int err;

	err = net_alloc(&net, &default_config);
	TEST_ERR(err);
	ASSERT_TRUE(net != NULL);

	ASSERT_TRUE( net_af_enabled(net, AF_INET));
	ASSERT_TRUE(!net_af_enabled(net, AF_INET6));

 out:
	mem_deref(net);
	return err;
}


static bool find_ipv4(const char *ifname, const struct sa *sa, void *arg)
{
	(void)ifname;

	if (sa_af(sa) != AF_INET || sa_is_loopback(sa) || sa_is_linklocal(sa))
		return false;

	sa_cpy(arg, sa);

	/* some OSes can not connect to port 0 */
	sa_set_port(arg, 5060);
	return true;
}


/* The OS reaches its own address from that same address: no traffic */
int test_network_route_laddr(void)
{
	struct config_net cfg = default_config;
	struct network *net = NULL;
	struct sa ip, vpn, lo, laddr;
	char ifname[64];
	int err;

	sa_init(&ip, AF_UNSPEC);
	net_if_apply(find_ipv4, &ip);
	if (!sa_isset(&ip, SA_ADDR)) {
		info("no IPv4 address -- skipping test %s\n", __func__);
		return 0;
	}

	err  = net_if_getname(ifname, sizeof(ifname), AF_INET, &ip);
	err |= sa_set_str(&vpn, "192.0.2.1", 0);
	err |= sa_set_str(&lo, "127.0.0.1", 5060);
	TEST_ERR(err);

	/* The list has only an address with no route to the destination */
	err = net_alloc(&net, &cfg);
	TEST_ERR(err);
	net_flush_addresses(net);
	err = net_add_address_ifname(net, &vpn, "vpn");
	TEST_ERR(err);

	ASSERT_TRUE(!net_laddr_for(net, &ip));
	err = net_route_laddr_get(net, &ip, &laddr);
	TEST_ERR(err);
	ASSERT_TRUE(sa_cmp(&ip, &laddr, SA_ADDR));

	/* Loopback stays rejected, and laddr is not touched */
	ASSERT_EQ(EADDRNOTAVAIL, net_route_laddr_get(net, &lo, &laddr));
	ASSERT_TRUE(sa_cmp(&ip, &laddr, SA_ADDR));
	net = mem_deref(net);

	/* net_interface is another interface: rejected */
	str_ncpy(cfg.ifname, "none", sizeof(cfg.ifname));
	err = net_alloc(&net, &cfg);
	TEST_ERR(err);
	ASSERT_EQ(EADDRNOTAVAIL, net_route_laddr_get(net, &ip, &laddr));
	net = mem_deref(net);

	/* net_interface is the interface of the route: accepted */
	str_ncpy(cfg.ifname, ifname, sizeof(cfg.ifname));
	err = net_alloc(&net, &cfg);
	TEST_ERR(err);
	err = net_route_laddr_get(net, &ip, &laddr);
	TEST_ERR(err);
	net = mem_deref(net);

	/* The address family is disabled: rejected */
	cfg.ifname[0] = '\0';
	cfg.af = AF_INET6;
	err = net_alloc(&net, &cfg);
	TEST_ERR(err);
	ASSERT_EQ(EADDRNOTAVAIL, net_route_laddr_get(net, &ip, &laddr));

 out:
	mem_deref(net);
	return err;
}
