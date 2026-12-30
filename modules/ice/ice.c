/**
 * @file ice.c ICE Module
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 */
#include <re.h>
#include <baresip.h>


/**
 * @defgroup ice ice
 *
 * Interactive Connectivity Establishment (ICE) for media NAT traversal
 *
 * This module enables ICE for NAT traversal. You can enable ICE
 * in your accounts file with the parameter ;medianat=ice.
 *
 * The TURN server can be reached over UDP, TCP (turn:..?transport=tcp)
 * or TLS (turns:..). TLS uses the sip_cafile, sip_capath and
 * sip_verify_server settings to verify the server.
 *
 */


enum {
	ICE_LAYER = 0,
	LPREF_INIT = UINT16_MAX / 2,
	TURN_LIFETIME = 60,
	TURN_CHANHDR_SIZE = 4
};

static struct {
	enum ice_policy policy;
	struct tls *tls;             /**< TLS context for turns: servers */
} ice = {
	ICE_POLICY_ALL,
	NULL
};

struct mnat_sess {
	struct list medial;
	struct sa srv;
	struct stun_dns *dnsq;
	struct sdp_session *sdp;
	struct tmr tmr_async;
	struct tmr tmr_conn_err;
	int conn_err;
	char lufrag[8];
	char lpwd[32];
	uint64_t tiebrk;
	bool turn;
	int proto;                   /**< TURN transport, UDP or TCP     */
	bool secure;                 /**< TURN over TLS                  */
	char *host;                  /**< TURN server name, for TLS      */
	bool offerer;
	char *user;
	char *pass;
	bool started;
	bool send_reinvite;
	mnat_estab_h *estabh;
	void *arg;
};

struct mnat_media {
	struct comp {
		struct mnat_media *m;         /* pointer to parent */
		struct stun_ctrans *ct_gath;
		struct sa laddr;
		unsigned id;
		void *sock;

		/* TURN over TCP or TLS */
		struct turnc *turnc;
		struct tcp_conn *tc;
		struct tls_conn *tlsc;
		struct udp_helper *uh;
		struct mbuf *mb;             /**< TCP receive buffer      */
		bool pending;                /**< TURN allocation pending */
	} compv[2];
	struct le le;
	struct mnat_sess *sess;
	struct sdp_media *sdpm;
	struct icem *icem;
	uint16_t lpref;
	bool gathered;
	bool complete;
	bool terminated;
	int nstun;                   /**< Number of pending STUN candidates  */
	mnat_connected_h *connh;
	void *arg;
};


static void gather_handler(int err, uint16_t scode, const char *reason,
			   void *arg);


static void call_gather_handler(int err, struct mnat_media *m, uint16_t scode,
				const char *reason)
{

	/* No more pending requests? */
	if (m->nstun != 0)
		return;

	debug("ice: all components gathered.\n");

	if (err)
		goto out;

	/* Eliminate redundant local candidates */
	icem_cand_redund_elim(m->icem);

	err = icem_comps_set_default_cand(m->icem);
	if (err) {
		warning("ice: set default cands failed (%m)\n", err);
		goto out;
	}

 out:
	gather_handler(err, scode, reason, m);
}


static void stun_resp_handler(int err, uint16_t scode, const char *reason,
			      const struct stun_msg *msg, void *arg)
{
	struct comp *comp = arg;
	struct mnat_media *m = comp->m;
	struct stun_attr *attr;
	struct ice_cand *lcand;

	if (m->terminated)
		return;

	--m->nstun;

	if (err || scode > 0) {
		warning("ice: comp %u: STUN Request failed: %m\n",
			comp->id, err);
		goto out;
	}

	debug("ice: srflx gathering for comp %u complete.\n", comp->id);

	/* base candidate */
	lcand = icem_cand_find(icem_lcandl(m->icem), comp->id, NULL);
	if (!lcand)
		goto out;

	attr = stun_msg_attr(msg, STUN_ATTR_XOR_MAPPED_ADDR);
	if (!attr)
		attr = stun_msg_attr(msg, STUN_ATTR_MAPPED_ADDR);
	if (!attr) {
		warning("ice: no Mapped Address in Response\n");
		err = EPROTO;
		goto out;
	}

	err = icem_lcand_add(m->icem, icem_lcand_base(lcand),
			     ICE_CAND_TYPE_SRFLX,
			     &attr->v.sa);

 out:
	call_gather_handler(err, m, scode, reason);
}


/** Gather Server Reflexive address */
static int send_binding_request(struct mnat_media *m, struct comp *comp)
{
	int err;

	if (comp->ct_gath)
		return EALREADY;

	debug("ice: gathering srflx for comp %u ..\n", comp->id);

	err = stun_request(&comp->ct_gath, icem_stun(m->icem), IPPROTO_UDP,
			   comp->sock, &m->sess->srv, 0,
			   STUN_METHOD_BINDING,
			   NULL, false, 0,
			   stun_resp_handler, comp, 1,
			   STUN_ATTR_SOFTWARE, stun_software);
	if (err)
		return err;

	++m->nstun;

	return 0;
}


static void turnc_handler(int err, uint16_t scode, const char *reason,
			  const struct sa *relay, const struct sa *mapped,
			  const struct stun_msg *msg, void *arg)
{
	struct comp *comp = arg;
	struct mnat_media *m = comp->m;
	struct ice_cand *lcand;
	(void)msg;

	if (m->terminated)
		return;

	--m->nstun;
	comp->pending = false;

	/* TURN failed, so we destroy the client */
	if (err || scode) {
		icem_set_turn_client(m->icem, comp->id, NULL);
	}

	if (err) {
		warning("{%u} TURN Client error: %m\n",
			      comp->id, err);
		goto out;
	}

	if (scode) {
		warning("{%u} TURN Client error: %u %s\n",
			      comp->id, scode, reason);

		/* a TURN server over TCP is no STUN server over UDP */
		if (m->sess->proto == IPPROTO_TCP)
			goto out;

		err = send_binding_request(m, comp);
		if (err)
			goto out;
		return;
	}

	debug("ice: relay gathered for comp %u (%u %s)\n",
	      comp->id, scode, reason);

	err = icem_lcand_add_base(m->icem, ICE_CAND_TYPE_RELAY, comp->id, 0,
				  NULL, ICE_TRANSP_UDP, relay);
	if (err)
		goto out;

	/* the mapped address of a TCP allocation is no UDP srflx */
	if (m->sess->proto == IPPROTO_TCP)
		goto out;

	lcand = icem_cand_find(icem_lcandl(m->icem), comp->id, NULL);
	if (!lcand)
		goto out;

	if (mapped) {
		err |= icem_lcand_add(m->icem, icem_lcand_base(lcand),
				      ICE_CAND_TYPE_SRFLX, mapped);
	}
	else {
		err |= send_binding_request(m, comp);
	}

 out:
	call_gather_handler(err, m, scode, reason);
}


/*
 * TURN over TCP and TLS
 *
 * One TCP or TLS connection per component carries the allocation and the
 * relayed traffic. A UDP helper below ICE takes what the component socket
 * sends to a peer with a TURN channel, and data received from the relay is
 * injected into the socket, so ICE, DTLS and RTP see an ordinary UDP socket.
 */

struct tcp_pkt {
	struct comp *comp;
	struct sa dst;
	struct mbuf *mb;
};


static void tcp_pkt_destructor(void *arg)
{
	struct tcp_pkt *pkt = arg;

	mem_deref(pkt->mb);
}


static void tcp_gather_failed(struct comp *comp, int err)
{
	struct mnat_media *m = comp->m;

	if (!comp->pending)
		return;

	comp->pending = false;
	--m->nstun;
	call_gather_handler(err, m, 0, "");
}


/* Runs on the re thread */
static void tcp_send_main(int err, void *arg)
{
	struct tcp_pkt *pkt = arg;
	struct comp *comp = pkt->comp;
	(void)err;

	err = turnc_send(comp->turnc, &pkt->dst, pkt->mb);
	if (err)
		debug("ice: comp %u: TURN send to %J failed (%m)\n",
		      comp->id, &pkt->dst, err);

	mem_deref(pkt);
}


/*
 * Audio is sent from its own thread, but the TCP and TLS connections may
 * only be used on the re thread, so packets are passed to it. The copy
 * also keeps the caller's mbuf intact: turnc_send() prepends a header and
 * pads it, and STUN transactions resend their mbuf.
 */
static bool tcp_send_handler(int *err, struct sa *dst, struct mbuf *mb,
			     void *arg)
{
	struct comp *comp = arg;
	struct tcp_pkt *pkt;
	size_t len;

	/* relay what TURN over UDP relays, send the rest directly */
	if (mbuf_pos(mb) < TURN_CHANHDR_SIZE ||
	    !turnc_chan_exists(comp->turnc, dst))
		return false;

	pkt = mem_zalloc(sizeof(*pkt), tcp_pkt_destructor);
	if (!pkt) {
		*err = ENOMEM;
		return true;
	}

	len = mbuf_get_left(mb);

	pkt->comp = comp;
	pkt->dst  = *dst;
	pkt->mb   = mbuf_alloc(TURN_CHANHDR_SIZE + len);
	if (!pkt->mb) {
		*err = ENOMEM;
		goto out;
	}

	mbuf_set_end(pkt->mb, TURN_CHANHDR_SIZE);
	mbuf_skip_to_end(pkt->mb);
	*err = mbuf_write_mem(pkt->mb, mbuf_buf(mb), len);
	if (*err)
		goto out;

	mbuf_set_pos(pkt->mb, TURN_CHANHDR_SIZE);

	*err = re_thread_async_main_id((intptr_t)comp, NULL,
				       tcp_send_main, pkt);
	if (!*err)
		return true;

 out:
	mem_deref(pkt);

	return true;
}


/*
 * Injects relayed data into the socket. A copy, as the jitter buffer keeps
 * the mbuf. Its headroom marks it as relayed, like data decapsulated by
 * TURN over UDP: ICE answers a check with the same headroom, which sends
 * the answer back through the relay.
 */
static void relay_recv(struct comp *comp, const struct sa *src,
		       const struct mbuf *mb_data)
{
	struct mbuf *mb;
	size_t len = mbuf_get_left(mb_data);

	mb = mbuf_alloc(TURN_CHANHDR_SIZE + len);
	if (!mb)
		return;

	mbuf_set_end(mb, TURN_CHANHDR_SIZE);
	mbuf_skip_to_end(mb);
	if (!mbuf_write_mem(mb, mbuf_buf(mb_data), len)) {
		mbuf_set_pos(mb, TURN_CHANHDR_SIZE);
		udp_recv_helper(comp->sock, src, mb, comp->uh);
	}

	mem_deref(mb);
}


static void tcp_recv_handler(struct mbuf *mb_pkt, void *arg)
{
	struct comp *comp = arg;
	int err = 0;

	/* re-assembly of STUN messages and ChannelData */
	if (comp->mb) {
		size_t pos = mbuf_pos(comp->mb);

		mbuf_skip_to_end(comp->mb);
		err = mbuf_write_mem(comp->mb,
				     mbuf_buf(mb_pkt), mbuf_get_left(mb_pkt));
		mbuf_set_pos(comp->mb, pos);
		if (err)
			goto out;
	}
	else {
		comp->mb = mem_ref(mb_pkt);
	}

	for (;;) {
		size_t len, padded, pos, end;
		struct sa src;
		uint16_t typ;

		if (mbuf_get_left(comp->mb) < 4)
			break;

		typ = ntohs(mbuf_read_u16(comp->mb));
		len = ntohs(mbuf_read_u16(comp->mb));
		mbuf_advance(comp->mb, -4);

		if (typ < 0x4000)
			len += STUN_HEADER_SIZE;
		else if (typ < 0x8000)
			len += TURN_CHANHDR_SIZE;
		else {
			err = EBADMSG;
			goto out;
		}

		/* ChannelData over TCP is padded to 4 bytes */
		padded = (len + 3) & ~(size_t)3;

		if (mbuf_get_left(comp->mb) < padded)
			break;

		pos = mbuf_pos(comp->mb);
		end = mbuf_end(comp->mb);
		mbuf_set_end(comp->mb, pos + len);

		if (!turnc_recv(comp->turnc, &src, comp->mb) &&
		    mbuf_get_left(comp->mb)) {
			relay_recv(comp, &src, comp->mb);
		}

		mbuf_set_end(comp->mb, end);
		mbuf_set_pos(comp->mb, pos + padded);

		if (!mbuf_get_left(comp->mb)) {
			comp->mb = mem_deref(comp->mb);
			break;
		}
	}

 out:
	if (err) {
		warning("ice: comp %u: TURN framing error (%m)\n",
			comp->id, err);
		comp->mb = mem_deref(comp->mb);
	}
}


static void tcp_estab_handler(void *arg)
{
	struct comp *comp = arg;
	struct mnat_media *m = comp->m;
	int err;

	info("ice: %s.%u: TURN over %s connected to %J\n",
	     sdp_media_name(m->sdpm), comp->id,
	     m->sess->secure ? "TLS" : "TCP", &m->sess->srv);

	err = turnc_alloc(&comp->turnc, stun_conf(icem_stun(m->icem)),
			  IPPROTO_TCP, comp->tc, 0, &m->sess->srv,
			  m->sess->user, m->sess->pass,
			  TURN_LIFETIME, turnc_handler, comp);
	if (!err)
		err = icem_set_turn_client(m->icem, comp->id, comp->turnc);
	if (err)
		tcp_gather_failed(comp, err);
}


static void tcp_close_handler(int err, void *arg)
{
	struct comp *comp = arg;
	struct mnat_media *m = comp->m;

	warning("ice: %s.%u: TURN over %s closed (%m)\n",
		sdp_media_name(m->sdpm), comp->id,
		m->sess->secure ? "TLS" : "TCP", err);

	tcp_gather_failed(comp, err ? err : ECONNRESET);
}


static int cand_gather_relayed_tcp(struct mnat_media *m, struct comp *comp)
{
	int err;

	err = udp_register_helper(&comp->uh, comp->sock, ICE_LAYER - 10,
				  tcp_send_handler, NULL, comp);
	if (err)
		return err;

	err = tcp_connect(&comp->tc, &m->sess->srv, tcp_estab_handler,
			  tcp_recv_handler, tcp_close_handler, comp);
	if (err)
		return err;

#ifdef USE_TLS
	if (m->sess->secure) {
		err = tls_start_tcp(&comp->tlsc, ice.tls, comp->tc, 0);
		if (err)
			return err;

		err = tls_set_verify_server(comp->tlsc, m->sess->host);
		if (err)
			return err;
	}
#endif

	comp->pending = true;
	++m->nstun;

	return 0;
}


static int cand_gather_relayed(struct mnat_media *m, struct comp *comp,
			       const char *username, const char *password)
{
	struct turnc *turnc = NULL;
	const int layer = ICE_LAYER - 10; /* below ICE stack */
	int err;

	if (m->sess->proto == IPPROTO_TCP)
		return cand_gather_relayed_tcp(m, comp);

	err = turnc_alloc(&turnc, stun_conf(icem_stun(m->icem)),
			  IPPROTO_UDP, comp->sock, layer, &m->sess->srv,
			  username, password,
			  TURN_LIFETIME, turnc_handler, comp);
	if (err)
		return err;

	err = icem_set_turn_client(m->icem, comp->id, turnc);
	if (err)
		goto out;

	++m->nstun;

 out:
	mem_deref(turnc);

	return err;
}


static int start_gathering(struct mnat_media *m,
			   const char *username, const char *password)
{
	unsigned i;
	int err = 0;

	/* for each component */
	for (i=0; i<2; i++) {
		struct comp *comp = &m->compv[i];

		if (!comp->sock)
			continue;

		if (m->sess->turn) {
			err |= cand_gather_relayed(m, comp,
						   username, password);
		}
		else
			err |= send_binding_request(m, comp);
	}

	return err;
}


static int icem_gather_srflx(struct mnat_media *m)
{
	if (!m)
		return EINVAL;

	return start_gathering(m, NULL, NULL);
}


static int icem_gather_relay(struct mnat_media *m,
		      const char *username, const char *password)
{
	if (!m || !username || !password)
		return EINVAL;

	return start_gathering(m, username, password);
}


static void ice_printf(struct mnat_media *m, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	debug("%s: %v", m ? sdp_media_name(m->sdpm) : "ICE", fmt, &ap);
	va_end(ap);
}


static void session_destructor(void *arg)
{
	struct mnat_sess *sess = arg;

	tmr_cancel(&sess->tmr_async);
	tmr_cancel(&sess->tmr_conn_err);
	list_flush(&sess->medial);
	mem_deref(sess->dnsq);
	mem_deref(sess->user);
	mem_deref(sess->pass);
	mem_deref(sess->host);
	mem_deref(sess->sdp);
}


static void media_destructor(void *arg)
{
	struct mnat_media *m = arg;
	unsigned i;

	m->terminated = true;

	list_unlink(&m->le);
	mem_deref(m->sdpm);
	mem_deref(m->icem);
	for (i=0; i<2; i++) {
		struct comp *comp = &m->compv[i];

		if (comp->uh)
			re_thread_async_main_cancel((intptr_t)comp);

		mem_deref(comp->ct_gath);
		mem_deref(comp->uh);
		mem_deref(comp->turnc);
		mem_deref(comp->tlsc);
		mem_deref(comp->tc);
		mem_deref(comp->mb);
		mem_deref(comp->sock);
	}
}


static bool candidate_handler(struct le *le, void *arg)
{
	return 0 != sdp_media_set_lattr(arg, false, ice_attr_cand, "%H",
					ice_cand_encode, le->data);
}


/**
 * Update the local SDP attributes, this can be called multiple times
 * when the state of the ICE machinery changes
 */
static int set_media_attributes(struct mnat_media *m)
{
	int err = 0;

	if (icem_mismatch(m->icem)) {
		err = sdp_media_set_lattr(m->sdpm, true,
					  ice_attr_mismatch, NULL);
		return err;
	}
	else {
		sdp_media_del_lattr(m->sdpm, ice_attr_mismatch);
	}

	/* Encode all my candidates */
	sdp_media_del_lattr(m->sdpm, ice_attr_cand);
	if (list_apply(icem_lcandl(m->icem), true, candidate_handler, m->sdpm))
		return ENOMEM;

	if (ice_remotecands_avail(m->icem)) {
		err |= sdp_media_set_lattr(m->sdpm, true,
					   ice_attr_remote_cand, "%H",
					   ice_remotecands_encode, m->icem);
	}

	return err;
}


static bool if_handler(const char *ifname, const struct sa *sa, void *arg)
{
	struct mnat_media *m = arg;
	uint16_t lpref;
	const struct sa *def;
	unsigned i;
	int err = 0;

	/* Skip loopback and link-local addresses */
	if (sa_is_loopback(sa) || sa_is_linklocal(sa))
		return false;

	if (!net_af_enabled(baresip_network(), sa_af(sa)))
		return false;

	lpref = m->lpref;

	/* Check for default routes */
	def = net_laddr_af(baresip_network(), sa_af(sa));
	if (sa_cmp(def, sa, SA_ADDR)) {
		if (sa_af(sa) == AF_INET6)
			lpref = UINT16_MAX;
		else
			lpref = UINT16_MAX - 1;
	}

	ice_printf(m, "added interface: %s:%j (local pref %u)\n",
		   ifname, sa, lpref);

	for (i=0; i<2; i++) {
		if (m->compv[i].sock)
			err |= icem_lcand_add_base(m->icem, ICE_CAND_TYPE_HOST,
						   i + 1, lpref, ifname,
						   ICE_TRANSP_UDP, sa);
	}

	if (err) {
		warning("ice: %s:%j: icem_cand_add: %m\n", ifname, sa, err);
	}

	/* Ensure each local preference is unique */
	--m->lpref;

	return false;
}


static int media_start(struct mnat_sess *sess, struct mnat_media *m)
{
	int err = 0;

	net_laddr_apply(baresip_network(), if_handler, m);

	if (sess->turn) {
		err = icem_gather_relay(m,
					sess->user, sess->pass);
	}
	else {
		err = icem_gather_srflx(m);
	}

	return err;
}


static void dns_handler(int err, const struct sa *srv, void *arg)
{
	struct mnat_sess *sess = arg;
	struct le *le;

	if (err)
		goto out;

	debug("ice: resolved %s-server to address %J\n",
	      sess->turn ? "TURN" : "STUN", srv);

	sess->srv = *srv;

	for (le=sess->medial.head; le; le=le->next) {

		struct mnat_media *m = le->data;

		err = media_start(sess, m);
		if (err)
			goto out;
	}

	return;

 out:
	sess->estabh(err, 0, NULL, sess->arg);
}


static void tmr_async_handler(void *arg)
{
	struct mnat_sess *sess = arg;
	struct le *le;

	for (le = sess->medial.head; le;) {
		struct mnat_media *m = le->data;
		le = le->next;

		net_laddr_apply(baresip_network(), if_handler, m);
		call_gather_handler(0, m, 0, "");
	}
}


#ifdef USE_TLS
static int tls_init(void)
{
	const struct config_sip *cfg = &conf_config()->sip;
	int err;

	if (ice.tls)
		return 0;

	err = tls_alloc(&ice.tls, TLS_METHOD_TLS, NULL, NULL);
	if (err)
		return err;

	if (str_isset(cfg->cafile) || str_isset(cfg->capath)) {
		err = tls_add_cafile_path(ice.tls,
				str_isset(cfg->cafile) ? cfg->cafile : NULL,
				str_isset(cfg->capath) ? cfg->capath : NULL);
		if (err) {
			warning("ice: TLS CA file/path failed (%m)\n", err);
			ice.tls = mem_deref(ice.tls);
			return err;
		}
	}

	if (!cfg->verify_server)
		tls_disable_verify_server(ice.tls);

	return 0;
}
#endif


static int session_alloc(struct mnat_sess **sessp,
			 const struct mnat *mnat, struct dnsc *dnsc,
			 int af, const struct stun_uri *srv,
			 const char *user, const char *pass,
			 struct sdp_session *ss, bool offerer,
			 mnat_estab_h *estabh, void *arg)
{
	struct mnat_sess *sess;
	const char *usage = NULL;
	int proto = IPPROTO_UDP;
	int err = 0;
	(void)mnat;

	if (!sessp || !dnsc || !ss || !estabh)
		return EINVAL;

	if (srv) {
		info("ice: new session with %s-server at %s (username=%s)\n",
		     srv->scheme == STUN_SCHEME_STUN ? "STUN" : "TURN",
		     srv->host, user);

		switch (srv->scheme) {

		case STUN_SCHEME_STUN:
			usage = stun_usage_binding;
			break;

		case STUN_SCHEME_TURN:
			usage = stun_usage_relay;
			proto = srv->proto;
			break;

#ifdef USE_TLS
		case STUN_SCHEME_TURNS:
			usage = stuns_usage_relay;
			proto = IPPROTO_TCP;
			err = tls_init();
			if (err)
				return err;
			break;
#endif

		default:
			return ENOTSUP;
		}

		if (proto != IPPROTO_UDP && proto != IPPROTO_TCP)
			return EPROTONOSUPPORT;
	}

	sess = mem_zalloc(sizeof(*sess), session_destructor);
	if (!sess)
		return ENOMEM;

	sess->sdp    = mem_ref(ss);
	sess->estabh = estabh;
	sess->arg    = arg;

	if (user && pass) {
		err  = str_dup(&sess->user, user);
		err |= str_dup(&sess->pass, pass);
		if (err)
			goto out;
	}

	rand_str(sess->lufrag, sizeof(sess->lufrag));
	rand_str(sess->lpwd,   sizeof(sess->lpwd));
	sess->tiebrk = rand_u64();
	sess->offerer = offerer;

	err |= sdp_session_set_lattr(ss, true,
				     ice_attr_ufrag, "%s", sess->lufrag);
	err |= sdp_session_set_lattr(ss, true,
				     ice_attr_pwd, "%s", sess->lpwd);
	if (err)
		goto out;

	if (srv) {
		sess->turn   = srv->scheme != STUN_SCHEME_STUN;
		sess->secure = srv->scheme == STUN_SCHEME_TURNS;
		sess->proto  = proto;

		err = str_dup(&sess->host, srv->host);
		if (err)
			goto out;

		err = stun_server_discover(&sess->dnsq, dnsc, usage,
					   proto == IPPROTO_TCP ?
					   stun_proto_tcp : stun_proto_udp,
					   af, srv->host, srv->port,
					   dns_handler, sess);
	}
	else {
		tmr_start(&sess->tmr_async, 1, tmr_async_handler, sess);
	}

 out:
	if (err)
		mem_deref(sess);
	else
		*sessp = sess;

	return err;
}


static bool verify_peer_ice(struct mnat_sess *ms)
{
	struct le *le;

	for (le = ms->medial.head; le; le = le->next) {
		struct mnat_media *m = le->data;
		struct sa raddr[2];
		unsigned i;

		if (!sdp_media_has_media(m->sdpm)) {
			info("ice: stream '%s' is disabled -- ignore\n",
			     sdp_media_name(m->sdpm));
			continue;
		}

		raddr[0] = *sdp_media_raddr(m->sdpm);
		sdp_media_raddr_rtcp(m->sdpm, &raddr[1]);

		for (i=0; i<2; i++) {
			if (m->compv[i].sock &&
			    sa_isset(&raddr[i], SA_ADDR) &&
			    !icem_verify_support(m->icem, i+1, &raddr[i])) {
				warning("ice: %s.%u: no remote candidates"
					" found (address = %J)\n",
					sdp_media_name(m->sdpm),
					i+1, &raddr[i]);
				return false;
			}
		}
	}

	return true;
}


static bool refresh_comp_laddr(struct mnat_media *m, unsigned id,
			       struct comp *comp, const struct sa *laddr)
{
	bool changed = false;

	if (!m || !comp || !comp->sock || !laddr)
		return false;

	if (!sa_cmp(&comp->laddr, laddr, SA_ALL)) {
		changed = true;

		ice_printf(m, "comp%u setting local: %J\n", id, laddr);
	}

	sa_cpy(&comp->laddr, laddr);

	if (id == 1)
		sdp_media_set_laddr(m->sdpm, &comp->laddr);
	else if (id == 2)
		sdp_media_set_laddr_rtcp(m->sdpm, &comp->laddr);

	return changed;
}


/*
 * Update SDP Media with local addresses
 */
static bool refresh_laddr(struct mnat_media *m,
			  const struct sa *laddr1,
			  const struct sa *laddr2)
{
	bool changed = false;

	changed |= refresh_comp_laddr(m, 1, &m->compv[0], laddr1);
	changed |= refresh_comp_laddr(m, 2, &m->compv[1], laddr2);

	return changed;
}


static bool all_gathered(const struct mnat_sess *sess)
{
	struct le *le;

	for (le = sess->medial.head; le; le = le->next) {

		struct mnat_media *m = le->data;

		if (!m->gathered)
			return false;
	}

	return true;
}


static bool all_completed(const struct mnat_sess *sess)
{
	struct le *le;

	/* Check all conncheck flags */
	LIST_FOREACH(&sess->medial, le) {
		struct mnat_media *mx = le->data;
		if (!mx->complete)
			return false;
	}

	return true;
}


static void gather_handler(int err, uint16_t scode, const char *reason,
			   void *arg)
{
	struct mnat_media *m = arg;
	mnat_estab_h *estabh = m->sess->estabh;

	if (err || scode) {
		warning("ice: gather error: %m (%u %s)\n",
			err, scode, reason);
	}
	else {
		refresh_laddr(m,
			      icem_cand_default(m->icem, 1),
			      icem_cand_default(m->icem, 2));

		info("ice: %s: Default local candidates: %J / %J\n",
		     sdp_media_name(m->sdpm),
		     &m->compv[0].laddr, &m->compv[1].laddr);

		(void)set_media_attributes(m);

		m->gathered = true;

		if (!all_gathered(m->sess))
			return;
	}

	if (err || scode)
		m->sess->estabh = NULL;

	if (estabh)
		estabh(err, scode, reason, m->sess->arg);
}


static void conn_err_handler(void *arg)
{
	struct mnat_sess *sess = arg;

	if (sess->estabh)
		sess->estabh(sess->conn_err, 0, NULL, sess->arg);
}


static int call_connected_handler(struct mnat_media *m)
{
	struct mnat_sess *sess = m->sess;
	const struct ice_cand *cand1, *cand2;
	int err;

	cand1 = icem_selected_rcand(m->icem, 1);
	cand2 = icem_selected_rcand(m->icem, 2);

	if (!m->connh || !cand1 || sess->conn_err)
		return 0;

	err = m->connh(icem_lcand_addr(cand1), icem_lcand_addr(cand2),
		       m->arg);
	if (err) {
		/* the callers use the session after this handler */
		sess->conn_err = err;
		tmr_start(&sess->tmr_conn_err, 0, conn_err_handler, sess);
	}

	return err;
}


/* True if the SDP default destination is the selected pair */
static bool sdp_raddr_selected(const struct mnat_media *m)
{
	struct sa raddr[2];
	unsigned i;

	raddr[0] = *sdp_media_raddr(m->sdpm);
	sdp_media_raddr_rtcp(m->sdpm, &raddr[1]);

	for (i=0; i<2; i++) {
		const struct ice_cand *cand;

		cand = icem_selected_rcand(m->icem, i+1);
		if (!m->compv[i].sock || !cand)
			continue;

		if (!sa_cmp(&raddr[i], icem_lcand_addr(cand), SA_ALL))
			return false;
	}

	return true;
}


static void conncheck_handler(int err, bool update, void *arg)
{
	struct mnat_media *m = arg;
	struct mnat_sess *sess = m->sess;
	bool sess_complete = false;

	if (m->terminated || sess->conn_err)
		return;

	info("ice: %s: connectivity check is complete (update=%d)\n",
	     sdp_media_name(m->sdpm), update);

	ice_printf(m, "Dumping media state: %H\n", icem_debug, m->icem);

	if (err) {
		warning("ice: connectivity check failed: %m\n", err);
	}
	else {
		bool changed;

		m->complete = true;

		changed = refresh_laddr(m,
					icem_selected_laddr(m->icem, 1),
					icem_selected_laddr(m->icem, 2));
		if (changed)
			sess->send_reinvite = true;

		(void)set_media_attributes(m);

		sess_complete = all_completed(sess);

		err = call_connected_handler(m);
		if (err)
			return;
	}

	/* call estab-handler and send re-invite */
	if (sess_complete && sess->send_reinvite && update) {

		info("ice: %s: sending Re-INVITE with updated"
		     " default candidates\n",
		     sdp_media_name(m->sdpm));

		sess->send_reinvite = false;
		sess->estabh(0, 0, NULL, sess->arg);
	}
}


static int ice_start(struct mnat_sess *sess)
{
	struct le *le;
	int err = 0;

	/* Update SDP media */
	if (sess->started) {

		LIST_FOREACH(&sess->medial, le) {
			struct mnat_media *m = le->data;

			ice_printf(NULL, "ICE Start: %H",
				   icem_debug, m->icem);

			icem_update(m->icem);

			refresh_laddr(m,
				      icem_selected_laddr(m->icem, 1),
				      icem_selected_laddr(m->icem, 2));

			err |= set_media_attributes(m);

			/* RFC 5245 9.3.1.4: the selected pair is kept
			   after an updated offer/answer */
			if (m->complete && !sdp_raddr_selected(m))
				(void)call_connected_handler(m);
		}

		return err;
	}

	/* Clear all conncheck flags */
	LIST_FOREACH(&sess->medial, le) {
		struct mnat_media *m = le->data;

		if (sdp_media_has_media(m->sdpm)) {
			m->complete = false;

			/* start ice if we have remote candidates */
			if (icem_rcand_ready(m->icem)) {

				err = icem_conncheck_start(m->icem);
				if (err)
					return err;
			}

			/* set the pair states
			   -- first media stream only */
			if (sess->medial.head == le) {
				ice_candpair_set_states(m->icem);
			}
		}
		else {
			m->complete = true;
		}
	}

	sess->started = true;

	return 0;
}


static int media_alloc(struct mnat_media **mp, struct mnat_sess *sess,
		       struct udp_sock *sock1, struct udp_sock *sock2,
		       struct sdp_media *sdpm,
		       mnat_connected_h *connh, void *arg)
{
	struct mnat_media *m;
	enum ice_role role;
	unsigned i;
	int err = 0;

	if (!mp || !sess || !sdpm)
		return EINVAL;

	m = mem_zalloc(sizeof(*m), media_destructor);
	if (!m)
		return ENOMEM;

	list_append(&sess->medial, &m->le, m);
	m->sdpm  = mem_ref(sdpm);
	m->sess  = sess;
	m->compv[0].sock = mem_ref(sock1);
	m->compv[1].sock = mem_ref(sock2);
	m->lpref = LPREF_INIT;

	if (sess->offerer)
		role = ICE_ROLE_CONTROLLING;
	else
		role = ICE_ROLE_CONTROLLED;

	err = icem_alloc(&m->icem, role, IPPROTO_UDP, ICE_LAYER,
			 sess->tiebrk, sess->lufrag, sess->lpwd,
			 conncheck_handler, m);
	if (err)
		goto out;

	icem_conf(m->icem)->debug  = LEVEL_DEBUG == log_level_get();
	icem_conf(m->icem)->rc	   = 4;
	icem_conf(m->icem)->policy = ice.policy;

	debug("ice: policy = %s\n",
	      ice.policy == ICE_POLICY_RELAY ? "relay" : "all");

	icem_set_conf(m->icem, icem_conf(m->icem));

	icem_set_name(m->icem, sdp_media_name(sdpm));

	for (i=0; i<2; i++) {
		m->compv[i].m = m;
		m->compv[i].id = i+1;
		if (m->compv[i].sock)
			err |= icem_comp_add(m->icem, i+1, m->compv[i].sock);
	}

	m->connh = connh;
	m->arg = arg;

	if (sa_isset(&sess->srv, SA_ALL))
		err |= media_start(sess, m);

 out:
	if (err)
		mem_deref(m);
	else {
		*mp = m;
	}

	return err;
}


static bool sdp_attr_handler(const char *name, const char *value, void *arg)
{
	struct mnat_sess *sess = arg;
	struct le *le;

	for (le = sess->medial.head; le; le = le->next) {
		struct mnat_media *m = le->data;

		(void)ice_sdp_decode(m->icem, name, value);
	}

	return false;
}


static bool media_attr_handler(const char *name, const char *value, void *arg)
{
	struct mnat_media *m = arg;
	return 0 != icem_sdp_decode(m->icem, name, value);
}


static int enable_turn_channels(struct mnat_sess *sess)
{
	struct le *le;
	int err = 0;

	for (le = sess->medial.head; le; le = le->next) {

		struct mnat_media *m = le->data;
		struct sa raddr[2];
		unsigned i;

		err |= set_media_attributes(m);

		raddr[0] = *sdp_media_raddr(m->sdpm);
		sdp_media_raddr_rtcp(m->sdpm, &raddr[1]);

		for (i=0; i<2; i++) {
			if (m->compv[i].sock && sa_isset(&raddr[i], SA_ALL))
				err |= icem_add_chan(m->icem, i+1, &raddr[i]);
		}
	}

	return err;
}


/** This can be called several times */
static int update(struct mnat_sess *sess)
{
	struct le *le;
	int err = 0;

	if (!sess)
		return EINVAL;

	/* SDP session */
	(void)sdp_session_rattr_apply(sess->sdp, NULL, sdp_attr_handler, sess);

	/* SDP medialines */
	for (le = sess->medial.head; le; le = le->next) {
		struct mnat_media *m = le->data;

		sdp_media_rattr_apply(m->sdpm, NULL, media_attr_handler, m);
	}

	/* 5.1.  Verifying ICE Support */
	if (verify_peer_ice(sess)) {
		err = ice_start(sess);
	}
	else if (sess->turn) {
		info("ice: ICE not supported by peer, fallback to TURN\n");
		err = enable_turn_channels(sess);
	}
	else {
		info("ice: ICE not supported by peer\n");

		LIST_FOREACH(&sess->medial, le) {
			struct mnat_media *m = le->data;

			err |= set_media_attributes(m);
		}
	}

	return err;
}


static void attr_handler(struct mnat_media *mm,
			 const char *name, const char *value)
{
	if (!mm)
		return;

	/* NOTE: this must be done before starting conncheck */
	sdp_media_rattr_apply(mm->sdpm, NULL, media_attr_handler, mm);

	int err = icem_sdp_decode(mm->icem, name, value);
	if (err) {
		warning("ice: sdp decode failed (%m)\n", err);
		return;
	}

	/* start ice if we have local candidates */
	if (!list_isempty(icem_lcandl(mm->icem))) {

		icem_conncheck_start(mm->icem);
	}
}


static struct mnat mnat_ice = {
	.id      = "ice",
	.ftag    = "+sip.ice",
	.wait_connected = true,
	.sessh   = session_alloc,
	.mediah  = media_alloc,
	.updateh = update,
	.attrh   = attr_handler,
};


static int module_init(void)
{
	char policy[16] = {0};

	mnat_register(baresip_mnatl(), &mnat_ice);

	conf_get_str(conf_cur(), "ice_policy", policy, sizeof(policy));

	if (0 == str_cmp(policy, "all"))
		ice.policy = ICE_POLICY_ALL;

	if (0 == str_cmp(policy, "relay"))
		ice.policy = ICE_POLICY_RELAY;

	return 0;
}


static int module_close(void)
{
	mnat_unregister(&mnat_ice);
	ice.tls = mem_deref(ice.tls);

	return 0;
}


EXPORT_SYM const struct mod_export DECL_EXPORTS(ice) = {
	"ice",
	"mnat",
	module_init,
	module_close,
};
