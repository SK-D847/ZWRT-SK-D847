/* SPDX-License-Identifier: GPL-2.0-only */
static bool d847_l2_auto;
module_param(d847_l2_auto, bool, 0600);
static bool d847_l2_download;
module_param(d847_l2_download, bool, 0600);
static bool d847_l2_tuple;
module_param(d847_l2_tuple, bool, 0600);

static bool d847_l2_ack(struct zx_pp_offload *o, const struct tcphdr *tcp)
{
	u32 pair = ((u32)ntohs(tcp->dest) << 16) | ntohs(tcp->source);
	int i;

	if (!tcp->dest || !tcp->source)
		return false;
	for (i = 0; i < ARRAY_SIZE(o->l2_ports); i++) {
		u32 old = READ_ONCE(o->l2_ports[i]);

		if (!old)
			old = cmpxchg(&o->l2_ports[i], 0, pair);
		if (!old || old == pair)
			return i < READ_ONCE(o->l2_count);
	}
	if (READ_ONCE(o->l2_count) == ARRAY_SIZE(o->l2_ports))
		WRITE_ONCE(o->l2_pressure, true);
	return false;
}

static bool d847_l2_submit(struct zx_eth *g, struct sk_buff *skb, unsigned int port)
{
	struct zx_pp_offload *o = g->offload;
	const struct iphdr *ip;
	const struct tcphdr *tcp;
	struct net_device *in, *br;
	int state;

	if (port >= ZX_ETH_PORTS || port >= 4 || !READ_ONCE(d847_l2_auto) ||
	    !o || !READ_ONCE(g->idm_ready) ||
	    !READ_ONCE(idm_up) || !skb->skb_iif ||
	    skb->len < ETH_HLEN + sizeof(*ip) + sizeof(*tcp) || skb->len > ETH_FRAME_LEN ||
	    (skb->len < 512 && !READ_ONCE(d847_l2_download)) ||
	    skb_is_nonlinear(skb) || skb_shared(skb) || skb_is_gso(skb) ||
	    skb_vlan_tag_present(skb) || skb->ip_summed == CHECKSUM_PARTIAL ||
	    !is_valid_ether_addr(skb->data) ||
	    ((struct ethhdr *)skb->data)->h_proto != htons(ETH_P_IP))
		return false;
	ip = (const struct iphdr *)(skb->data + ETH_HLEN);
	if (ip->version != 4 || ip->ihl != 5 || ip_is_fragment(ip) ||
	    ip->protocol != IPPROTO_TCP || ntohs(ip->tot_len) + ETH_HLEN != skb->len ||
	    ipv4_is_multicast(ip->daddr) || ipv4_is_lbcast(ip->daddr) ||
	    ipv4_is_multicast(ip->saddr) || ipv4_is_lbcast(ip->saddr) ||
	    ip->daddr == htonl(0xc0a84d01) || ip->saddr == htonl(0xc0a84d01))
		return false;
	tcp = (const struct tcphdr *)(ip + 1);
	if (!tcp->ack || tcp->syn || tcp->fin || tcp->rst || tcp->doff < 5 ||
	    ntohs(ip->tot_len) < sizeof(*ip) + tcp->doff * 4 ||
	    (skb->len < 512 && ntohs(ip->tot_len) != sizeof(*ip) + tcp->doff * 4))
		return false;
	state = atomic_read_acquire(&o->l2_armed);
	if (state == 0) {
		rcu_read_lock();
		in = dev_get_by_index_rcu(&init_net, skb->skb_iif);
		br = in ? netdev_master_upper_dev_get_rcu(in) : NULL;
		if (br && netif_is_bridge_master(br) && zx_idm_slot(in) == 8 &&
		    netdev_master_upper_dev_get_rcu(skb->dev) == br &&
		    !ether_addr_equal(br->dev_addr, skb->data + ETH_ALEN) &&
		    atomic_cmpxchg(&o->l2_armed, 0, -1) == 0) {
			o->l2_src = ip->saddr;
			o->l2_dst = ip->daddr;
			o->l2_iif = skb->skb_iif;
			o->l2_lan = port;
			memset(o->l2_ports, 0, sizeof(o->l2_ports));
			if (skb->len < 512)
				d847_l2_ack(o, tcp);
			ether_addr_copy(o->l2_mac, skb->data);
			ether_addr_copy(o->l2_mac + ETH_ALEN, skb->data + ETH_ALEN);
			atomic_set(&o->l2_seen, 1);
			atomic_set(&o->l2_data, skb->len >= 512);
			atomic_set_release(&o->l2_armed, 1);
		}
		rcu_read_unlock();
		return false;
	}
	if (state < 1 || skb->skb_iif != o->l2_iif)
		return false;
	if (ip->saddr != o->l2_src || ip->daddr != o->l2_dst) {
		if (state == 2 && !o->l2_down && port == o->l2_lan && skb->len >= 512)
			atomic_add(skb->len, &o->l2_other);
		return false;
	}
	if (!ether_addr_equal(o->l2_mac, skb->data) ||
	    !ether_addr_equal(o->l2_mac + ETH_ALEN, skb->data + ETH_ALEN))
		return false;
	if (port != o->l2_lan) {
		atomic_cmpxchg(&o->l2_armed, 2, -2);
		return false;
	}
	if (state == 1) {
		if (skb->len >= 512)
			atomic_inc(&o->l2_data);
		else
			d847_l2_ack(o, tcp);
		atomic_inc(&o->l2_seen);
		return false;
	}
	if (o->l2_down) {
		if (skb->len < 512) {
			/* Only an installed tuple may keep the download table alive. */
			if (!o->l2_tuple || d847_l2_ack(o, tcp))
				WRITE_ONCE(o->l2_used, jiffies);
		} else {
			atomic_add(skb->len, &o->l2_reverse);
		}
		return false;
	}
	if (skb->len < 512) {
		atomic_inc(&o->l2_reverse);
		return false;
	}
	if (READ_ONCE(g->idm_tx_inflight) >= ZX_IDM_TX_RING_DEPTH - 64)
		return false;
	WRITE_ONCE(o->l2_used, jiffies);
	if (zx279131_idm_xmit(g, skb, 1, 0))
		atomic_set(&o->l2_armed, -2);
	return true;
}

static struct net_device *d847_l2_path(struct zx_pp_offload *o)
{
	struct net_device *ap = __dev_get_by_index(&init_net, o->l2_iif);
	struct net_device *lan = o->eth->ports[o->l2_lan] ? o->eth->ports[o->l2_lan]->netdev : NULL;
	struct net_device *br = ap ? netdev_master_upper_dev_get(ap) : NULL;

	if (!lan || !br || !netif_is_bridge_master(br) || br_vlan_enabled(br) ||
	    zx_idm_slot(ap) != 8 || netdev_master_upper_dev_get(lan) != br ||
	    !netif_carrier_ok(lan) || !netif_running(ap) ||
	    br_port_get_stp_state(ap) != BR_STATE_FORWARDING ||
	    br_port_get_stp_state(lan) != BR_STATE_FORWARDING ||
	    br_port_flag_is_set(ap, BR_ISOLATED) || br_port_flag_is_set(lan, BR_ISOLATED) ||
	    br_fdb_find_port(br, o->l2_mac + ETH_ALEN, 0) != ap ||
	    br_fdb_find_port(br, o->l2_mac, 0) != lan)
		return NULL;
	return ap;
}

static u32 d847_l2_rule(const struct zx_pp_offload *o, bool down)
{
	if (!down)
		return 38;
	return o->l2_tuple ? ZX_PP_RULE_L3_V4 : 4U * (o->l2_lan + 1U) + 2U;
}

static u16 d847_l2_gem(const struct zx_pp_offload *o, bool down)
{
	return down ? 48 : (o->l2_lan + 1U) << 1;
}

static int d847_l2_hash(struct zx_pp_offload *o, bool down, u32 pair, u16 *index)
{
	struct zx_eth *g = o->eth;
	u32 w[18] = {}, zero[2] = {};
	u32 src = ntohl(down ? o->l2_dst : o->l2_src);
	u32 dst = ntohl(down ? o->l2_src : o->l2_dst);
	u32 rule = d847_l2_rule(o, down);
	u32 gem = d847_l2_gem(o, down);
	u16 hash;
	int ret;

	if (down && o->l2_tuple && !pair)
		return -EINVAL;
	w[0] = BIT(30) | (gem << 14) | (30U << 9) | BIT(7) | 4U;
	w[1] = 0x38008000;
	w[2] = 0x04040004;
	if (down && o->l2_tuple)
		w[2] |= o->l2_mtu << 4;
	zx_pp_set_bits(w, 110, IPPROTO_TCP, 8);
	zx_pp_set_bits(w, 126, src >> 16, 16);
	zx_pp_set_bits(w, 142, src & 0xffff, 16);
	zx_pp_set_bits(w, 158, dst >> 16, 16);
	zx_pp_set_bits(w, 174, dst & 0xffff, 16);
	if (down && o->l2_tuple) {
		zx_pp_set_bits(w, 190, pair >> 16, 16);
		zx_pp_set_bits(w, 206, pair & 0xffff, 16);
	}
	w[14] = rule << 16;
	ret = zx_pp_alloc_hash_addr(o, w, &hash);
	if (ret)
		return ret;
	w[16] = BIT(31) | ((hash + 1U) << 20) | 3U;
	w[17] = 1;
	ret = zx_pp_cla_write(g, 28, hash + 1, zero, 2);
	if (!ret)
		ret = zx_pp_cla_write_hash(g, hash, w);
	if (ret) {
		clear_bit(hash, o->hash_used);
		return ret;
	}
	*index = hash;
	return 0;
}

static void d847_l2_extend(struct zx_pp_offload *o)
{
	while (o->l2_tuple && o->l2_count < ARRAY_SIZE(o->l2_ports)) {
		u32 pair = READ_ONCE(o->l2_ports[o->l2_count]);

		if (!pair || d847_l2_hash(o, true, pair, &o->l2_hash[o->l2_count]))
			break;
		o->l2_active[o->l2_count] = jiffies;
		WRITE_ONCE(o->l2_count, o->l2_count + 1);
	}
}

static int d847_l2_install(struct zx_pp_offload *o, struct net_device *ap)
{
	struct zx_eth *g = o->eth;
	struct zx_pp_flow_entry *e;
	u32 data = atomic_read(&o->l2_data);
	bool down = data < 16 || (READ_ONCE(d847_l2_download) &&
			READ_ONCE(idm_wifi) && atomic_read(&o->l2_seen) >= 2U * data);
	u16 hash;
	int ret;

	if (!ap || !o->enabled || o->flows_active ||
	    (down && (!READ_ONCE(d847_l2_download) || !READ_ONCE(idm_wifi))))
		return -EBUSY;
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	o->l2_slot = -1;
	o->l2_tuple = down && READ_ONCE(d847_l2_tuple);
	o->l2_mtu = min_t(u32, READ_ONCE(ap->mtu), ZX_PP_MTU_VALUE);
	if (down) {
		o->l2_slot = zx_pp_rx_mac_acquire(o, o->l2_mac + ETH_ALEN);
		if (o->l2_slot < 0) {
			ret = -ENOSPC;
			goto fail;
		}
		zx279131_idm_set_wifi_dev(g, 8, ap);
	}
	ret = d847_l2_hash(o, down, READ_ONCE(o->l2_ports[0]), &hash);
	if (ret) {
		zx_pp_rx_mac_release(o, o->l2_slot);
		goto fail;
	}
	if (down) {
		o->l2_hash[0] = hash;
		o->l2_active[0] = jiffies;
		WRITE_ONCE(o->l2_count, 1);
		d847_l2_extend(o);
	}
	e->cookie = (unsigned long)&o->l2_work;
	e->is_wifi_in = !down;
	e->in_ifindex = down ? g->ports[o->l2_lan]->netdev->ifindex : o->l2_iif;
	e->out_ifindex = down ? o->l2_iif : g->ports[o->l2_lan]->netdev->ifindex;
	e->last_used = jiffies;
	e->hash_addr = hash;
	e->stat_idx = hash + 1;
	e->is_bridge = true;
	e->dir = ZX_PP_DIR_UP;
	e->rule_idx = d847_l2_rule(o, down);
	e->in_port = down ? o->l2_lan : 24;
	e->out_port = down ? 24 : o->l2_lan;
	e->tcont_idx = 30;
	e->gem_id = d847_l2_gem(o, down);
	e->l4_proto = IPPROTO_TCP;
	hash_add(o->flow_ht, &e->hnode, e->cookie);
	list_add_tail(&e->list, &o->flow_list);
	o->flows_active++;
	o->flows_added++;
	zx_pp_sync_cla_mode_locked(o);
	o->l2_used = jiffies;
	o->l2_down = down;
	o->l2_rx_errors = atomic64_read(&g->idm_rx_drops) + atomic64_read(&g->idm_rx_unmapped);
	o->l2_tx = zx_pp_rd(g, 0x20070);
	o->l2_sent = atomic64_read(down ? &g->idm_rx_pkts : &g->idm_tx_pkts);
	o->l2_drop = zx_pp_rd(g, 0x14064);
	atomic_set(&o->l2_reverse, 0);
	atomic_set(&o->l2_other, 0);
	o->l2_other_votes = 0;
	o->l2_votes = 0;
	WRITE_ONCE(o->l2_pressure, false);
	atomic_set_release(&o->l2_armed, 2);
	return 0;
fail:
	kfree(e);
	return ret;
}

/* Quiesce ACK learning before moving the last installed tuple into a hole. */
static void d847_l2_reclaim(struct zx_pp_offload *o, struct zx_pp_flow_entry *e)
{
	u32 zero[18] = {}, sta[2];
	int i, last = o->l2_count - 1;
	u16 h;

	if (!o->l2_tuple || o->l2_count != ARRAY_SIZE(o->l2_ports) ||
	    !READ_ONCE(o->l2_pressure))
		return;
	WRITE_ONCE(o->l2_pressure, false);
	for (i = 0; i <= last; i++)
		if (time_after_eq(jiffies, o->l2_active[i] + HZ))
			break;
	if (i > last || atomic_cmpxchg(&o->l2_armed, 2, -1) != 2)
		return;
	synchronize_net();
	h = o->l2_hash[i];
	if (zx_pp_cla_write_hash(o->eth, h, zero)) {
		o->l2_clear_err++;
		goto resume;
	}
	if (!zx_pp_cla_read(o->eth, 28, h + 1, sta, 2)) {
		e->total_bytes += sta[0];
		o->hw_bytes_total += sta[0];
	} else {
		o->l2_read_err++;
	}
	/* Quarantine the address if any auxiliary RAM could not be cleared. */
	if (zx_pp_cla_write(o->eth, 28, h + 1, zero, 2) ||
	    zx_pp_cla_write(o->eth, 29, h, zero, 1) ||
	    zx_pp_cla_write(o->eth, 30, h, zero, 1))
		o->l2_clear_err++;
	else
		clear_bit(h, o->hash_used);
	o->l2_ports[i] = o->l2_ports[last];
	o->l2_hash[i] = o->l2_hash[last];
	o->l2_active[i] = o->l2_active[last];
	o->l2_ports[last] = 0;
	o->l2_count = last;
	if (!i) {
		e->hash_addr = o->l2_hash[0];
		e->stat_idx = e->hash_addr + 1;
	}
	o->l2_reclaimed++;
resume:
	atomic_set_release(&o->l2_armed, 2);
}

static bool d847_l2_relearn(struct zx_pp_offload *o, u64 bytes, bool valid)
{
	u32 reverse = atomic_xchg(&o->l2_reverse, 0);
	bool prefer;

	if (!o->l2_down) {
		u32 other = atomic_xchg(&o->l2_other, 0);

		if (!valid || bytes >= 128 * 1024 || other < 1024 * 1024)
			o->l2_other_votes = 0;
		else if (++o->l2_other_votes >= 2) {
			o->l2_yields++;
			return true;
		}
	}

	/* Download ACKs are only a hint. Require sustained, clear dominance. */
	if (o->l2_down)
		prefer = reverse >= 64 * 512 && reverse > 2 * bytes;
	else
		prefer = READ_ONCE(d847_l2_download) && READ_ONCE(idm_wifi) &&
			 reverse >= 64 && (u64)reverse * 512 > 2 * bytes;
	if (!valid || !prefer) {
		o->l2_votes = 0;
		return false;
	}
	if (++o->l2_votes < 2)
		return false;
	o->l2_switches++;
	return true;
}

static void d847_l2_tick(struct work_struct *work)
{
	struct zx_pp_offload *o = container_of(to_delayed_work(work),
					       struct zx_pp_offload, l2_work);
	struct zx_eth *g = o->eth;
	struct zx_pp_flow_entry *e;
	unsigned long delay = msecs_to_jiffies(200);
	int state;
	bool ready;

	if (!rtnl_trylock()) {
		schedule_delayed_work(&o->l2_work, msecs_to_jiffies(50));
		return;
	}
	mutex_lock(&o->lock);
	state = atomic_read_acquire(&o->l2_armed);
	ready = READ_ONCE(d847_l2_auto) && READ_ONCE(g->idm_ready) &&
		READ_ONCE(idm_up) && o->enabled;
	if (state == 1) {
		if (!ready || atomic_read(&o->l2_seen) < 64 ||
		    d847_l2_install(o, d847_l2_path(o))) {
			atomic_set(&o->l2_armed, -1);
			synchronize_net();
			atomic_set_release(&o->l2_armed, 0);
		}
	} else if (state == 2 || state == -2) {
		u64 sent = atomic64_read(&g->idm_tx_pkts) - o->l2_sent;
		u32 tx = zx_pp_rd(g, 0x20070) - o->l2_tx;
		bool bad;

		if (o->l2_down) {
			u64 rx = atomic64_read(&g->idm_rx_pkts) - o->l2_sent;

			ready = ready && READ_ONCE(d847_l2_download) && READ_ONCE(idm_wifi);
			bad = state == -2 || tx > rx + 1024ULL ||
			      atomic64_read(&g->idm_rx_drops) + atomic64_read(&g->idm_rx_unmapped) != o->l2_rx_errors;
		} else {
			bad = state == -2 || sent > tx + 128ULL ||
			      zx_pp_rd(g, 0x14064) != o->l2_drop;
		}
		if (ready) {
			struct net_device *ap = d847_l2_path(o);

			ready = ap && (!o->l2_tuple ||
				o->l2_mtu == min_t(u32, READ_ONCE(ap->mtu), ZX_PP_MTU_VALUE));
		}

		e = zx_pp_flow_lookup(o, (unsigned long)&o->l2_work);
		if (!ready || !e || bad || time_after(jiffies, READ_ONCE(o->l2_used) + HZ)) {
			if (e)
				zx_pp_flow_remove_locked(o, e);
			if (bad)
				delay = 5 * HZ;
		} else {
			u64 bytes = 0;
			bool valid = true;
			u32 sta[2];
			int i;

			if (o->l2_down)
				d847_l2_extend(o);
			for (i = 0; i < (o->l2_down ? o->l2_count : 1); i++) {
				u16 idx = i ? o->l2_hash[i] + 1 : e->stat_idx;

				if (zx_pp_cla_read(g, 28, idx, sta, 2)) {
					o->l2_read_err++;
					valid = false;
					continue;
				}
				bytes += sta[0];
				if (o->l2_tuple && sta[0])
					o->l2_active[i] = jiffies;
			}
			e->total_bytes += bytes;
			o->hw_bytes_total += bytes;
			e->last_used = READ_ONCE(o->l2_used);
			if (d847_l2_relearn(o, bytes, valid)) {
				zx_pp_flow_remove_locked(o, e);
				delay = msecs_to_jiffies(50);
			} else if (valid && o->l2_down) {
				d847_l2_reclaim(o, e);
			}
		}
	}
	mutex_unlock(&o->lock);
	rtnl_unlock();
	schedule_delayed_work(&o->l2_work, delay);
}
