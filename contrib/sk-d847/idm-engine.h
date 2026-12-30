/* SPDX-License-Identifier: GPL-2.0-only */
static const bool idm_rx_coherent = false;
static const bool idm_tx_coherent = false;
static bool idm_wifi = true;
module_param(idm_wifi, bool, 0600);
static bool idm_up = true;
module_param(idm_up, bool, 0600);

static int zx_idm_slot(const struct net_device *dev)
{
	if (!dev || !dev->ieee80211_ptr || !net_eq(dev_net(dev), &init_net))
		return -1;
	if (!strcmp(dev->name, "phy0-ap0"))
		return 0;
	return !strcmp(dev->name, "phy1-ap0") ? 8 : -1;
}
static void zx_idm_rx_arm_desc(struct zx_eth *eth, u32 i, struct page *page,
			       dma_addr_t pa)
{
	struct zx_idm_rx_desc *d = &eth->idm_rx_ring[i];

	eth->idm_rx_page[i] = page;
	eth->idm_rx_dma[i] = pa;
	d->len = 0;
	d->ssid = 0;
	d->idm = 0;
	dma_wmb();
	d->buf_pa = cpu_to_le32(lower_32_bits(pa));
}

static struct page *zx_idm_alloc_rx_buf(struct zx_eth *eth, dma_addr_t *pa_out)
{
	struct page *page;
	dma_addr_t pa;

	page = page_pool_dev_alloc_pages(eth->idm_pool);
	if (!page)
		return NULL;

	pa = page_pool_get_dma_addr(page) + ZX_IDM_HEADROOM;
	if (unlikely(upper_32_bits(pa))) {
		page_pool_put_full_page(eth->idm_pool, page, false);
		return NULL;
	}

	if (unlikely(!idm_rx_coherent))
		dma_sync_single_for_device(eth->dev, pa, ZX_IDM_BUF_SIZE,
					   DMA_FROM_DEVICE);

	*pa_out = pa;
	return page;
}

static void zx_idm_tx_reclaim_locked(struct zx_eth *eth)
{
	u32 done;

	while (eth->idm_tx_inflight &&
	       (done = zx_sw_rd(eth, IDM_TX_DONE) & 0xffffU) > 0) {
		u32 budget = min3(done, eth->idm_tx_inflight, 256U);
		u32 n = 0;

		while (n < budget) {
			u32 i = eth->idm_tx_cons & (ZX_IDM_TX_RING_DEPTH - 1);
			struct sk_buff *skb = eth->idm_tx_skb[i];

			if (!skb)
				break;
			if (eth->idm_tx_mapped[i]) {
				dma_unmap_single(eth->dev, eth->idm_tx_dma[i],
						 eth->idm_tx_len[i],
						 DMA_TO_DEVICE);
				eth->idm_tx_mapped[i] = 0;
			}
			eth->idm_tx_skb[i] = NULL;
			dev_consume_skb_any(skb);
			eth->idm_tx_cons++;
			eth->idm_tx_inflight--;
			n++;
		}
		if (!n)
			break;
		wmb();
		zx_sw_wr(eth, IDM_TX_DOORBELL, n);
	}
}

static enum hrtimer_restart zx_idm_tx_timer_fn(struct hrtimer *t)
{
	struct zx_eth *eth = container_of(t, struct zx_eth, idm_tx_timer);
	unsigned long flags;
	bool keep;

	spin_lock_irqsave(&eth->idm_tx_lock, flags);
	zx_idm_tx_reclaim_locked(eth);
	keep = eth->idm_tx_inflight > 0 && eth->idm_ready;
	spin_unlock_irqrestore(&eth->idm_tx_lock, flags);

	if (keep) {
		hrtimer_forward_now(t, ns_to_ktime(ZX_IDM_TX_TIMER_NS));
		return HRTIMER_RESTART;
	}
	return HRTIMER_NORESTART;
}

static int zx_idm_poll(struct napi_struct *napi, int budget)
{
	struct zx_eth *eth = container_of(napi, struct zx_eth, idm_napi);
	unsigned long flags;
	int done = 0;

	if (READ_ONCE(eth->idm_tx_inflight)) {
		spin_lock_irqsave(&eth->idm_tx_lock, flags);
		zx_idm_tx_reclaim_locked(eth);
		spin_unlock_irqrestore(&eth->idm_tx_lock, flags);
	}

	while (done < budget) {
		u32 avail = zx_sw_rd(eth, IDM_RX_READY) & 0xffffU;
		struct net_device *last_wifi_dev = NULL;
		struct sk_buff_head tx_list;
		struct sk_buff *skb;
		u64 batch_pkts = 0, batch_bytes = 0;
		u64 batch_drops = 0, batch_unmapped = 0;
		u32 batch, n;
		int last_slot = -1;

		if (!avail)
			break;

		batch = min3(avail, (u32)(budget - done), 64U);
		__skb_queue_head_init(&tx_list);

		rcu_read_lock();
		for (n = 0; n < batch; n++) {
			struct zx_idm_rx_desc *d;
			struct page *page, *new_page;
			struct net_device *wifi_dev;
			dma_addr_t old_pa, new_pa;
			u32 i, len;
			u8 ssid_raw, chan, slot;

			if (n + 1 < batch) {
				u32 next_i = (eth->idm_rx_cons + 1) &
					     (ZX_IDM_RX_RING_DEPTH - 1);
				struct page *next_page = eth->idm_rx_page[next_i];

				prefetch(&eth->idm_rx_ring[next_i]);
				if (likely(next_page))
					prefetch((u8 *)page_address(next_page) +
						 ZX_IDM_HEADROOM);
			}

			i = eth->idm_rx_cons & (ZX_IDM_RX_RING_DEPTH - 1);
			d = &eth->idm_rx_ring[i];
			dma_rmb();

			len = le16_to_cpu(d->len) & 0x7ffU;
			ssid_raw = d->ssid;
			WRITE_ONCE(eth->idm_last, (d->idm << 8) | ssid_raw);
			chan = (d->idm >> 7) & 1U;
			page = eth->idm_rx_page[i];
			old_pa = eth->idm_rx_dma[i];

			new_page = zx_idm_alloc_rx_buf(eth, &new_pa);
			if (!new_page) {
				/* Re-arm existing buffer in-place so the RX ring never stalls. */
				if (page) {
					if (unlikely(!idm_rx_coherent))
						dma_sync_single_for_device(eth->dev,
									   old_pa,
									   ZX_IDM_BUF_SIZE,
									   DMA_FROM_DEVICE);
					zx_idm_rx_arm_desc(eth, i, page, old_pa);
				}
				batch_drops++;
				eth->idm_rx_cons++;
				continue;
			}

			zx_idm_rx_arm_desc(eth, i, new_page, new_pa);

			if (!page || len < ETH_HLEN || len > ZX_IDM_BUF_SIZE ||
			    !(ssid_raw & BIT(3))) {
				if (page)
					page_pool_recycle_direct(eth->idm_pool,
								 page);
				batch_drops++;
				eth->idm_rx_cons++;
				continue;
			}

			slot = (chan << 3) | (ssid_raw & 0x7U);

			if (slot != last_slot) {
				wifi_dev = rcu_dereference(eth->idm_wifi_devs[slot]);
				if (unlikely(!wifi_dev || !netif_running(wifi_dev)))
					wifi_dev = NULL;
				last_slot = slot;
				last_wifi_dev = wifi_dev;
			} else {
				wifi_dev = last_wifi_dev;
			}

			if (unlikely(!wifi_dev)) {
				page_pool_recycle_direct(eth->idm_pool, page);
				batch_unmapped++;
				eth->idm_rx_cons++;
				continue;
			}

			if (unlikely(!idm_rx_coherent))
				dma_sync_single_for_cpu(eth->dev, old_pa, len,
							DMA_FROM_DEVICE);
			skb = napi_build_skb(page_address(page), PAGE_SIZE);
			if (unlikely(!skb)) {
				page_pool_recycle_direct(eth->idm_pool, page);
				batch_drops++;
				eth->idm_rx_cons++;
				continue;
			}

			skb_mark_for_recycle(skb);
			skb_reserve(skb, ZX_IDM_HEADROOM);
			skb_put(skb, len);
			skb->dev = wifi_dev;
			skb_reset_mac_header(skb);
			skb_set_network_header(skb, ETH_HLEN);
			skb->protocol = eth_hdr(skb)->h_proto;
			skb->ip_summed = CHECKSUM_UNNECESSARY;

			__skb_queue_tail(&tx_list, skb);
			batch_pkts++;
			batch_bytes += len;
			eth->idm_rx_cons++;
		}

		/*
		 * Commit consumed/re-armed RX count to IDM_RX_DOORBELL before
		 * bursting packets into Wi-Fi TX so SQMG never stalls on ring space.
		 */
		wmb();
		zx_sw_wr(eth, IDM_RX_DOORBELL, batch | (batch << 16));

		while ((skb = __skb_dequeue(&tx_list)) != NULL)
			dev_queue_xmit(skb);
		rcu_read_unlock();

		if (batch_pkts) {
			atomic64_add(batch_pkts, &eth->idm_rx_pkts);
			atomic64_add(batch_bytes, &eth->idm_rx_bytes);
		}
		if (batch_drops)
			atomic64_add(batch_drops, &eth->idm_rx_drops);
		if (batch_unmapped)
			atomic64_add(batch_unmapped, &eth->idm_rx_unmapped);

		done += (int)batch;
	}

	if (done < budget && napi_complete_done(napi, done)) {
		unsigned long irq_flags;

		local_irq_save(irq_flags);
		zx_sw_wr(eth, IDM_INT_MASK, zx_sw_rd(eth, IDM_INT_MASK) & ~IDM_INT_RX);
		local_irq_restore(irq_flags);
	}

	return done;
}

static irqreturn_t zx_idm_irq(int irq, void *dev_id)
{
	struct zx_eth *eth = dev_id;
	u32 st = zx_sw_rd(eth, IDM_INT_STAT) & 0xffffU;
	u32 mask = zx_sw_rd(eth, IDM_INT_MASK);

	if (!(st & IDM_INT_RX & ~mask))
		return IRQ_NONE;

	zx_sw_wr(eth, IDM_INT_MASK, mask | IDM_INT_RX | IDM_INT_TX);
	napi_schedule(&eth->idm_napi);
	return IRQ_HANDLED;
}

static int zx_idm_init(struct platform_device *pdev, struct zx_eth *eth)
{
	u32 v;
	int i, ret;

	eth->idm_irq = platform_get_irq_optional(pdev, 1);
	if (eth->idm_irq <= 0) {
		dev_info(eth->dev, "IDM IRQ missing in DT, Wi-Fi offload via IDM disabled\n");
		return 0;
	}

	spin_lock_init(&eth->idm_tx_lock);
	hrtimer_setup(&eth->idm_tx_timer, zx_idm_tx_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	eth->idm_rx_ring = dmam_alloc_coherent(eth->dev,
					       ZX_IDM_RX_RING_DEPTH *
					       sizeof(*eth->idm_rx_ring),
					       &eth->idm_rx_pa, GFP_KERNEL);
	eth->idm_tx_ring = dmam_alloc_coherent(eth->dev,
					       ZX_IDM_TX_RING_DEPTH *
					       sizeof(*eth->idm_tx_ring),
					       &eth->idm_tx_pa, GFP_KERNEL);
	if (!eth->idm_rx_ring || !eth->idm_tx_ring)
		return -ENOMEM;

	if (upper_32_bits(eth->idm_rx_pa) || upper_32_bits(eth->idm_tx_pa) ||
	    ((eth->idm_rx_pa | eth->idm_tx_pa) & 0x3fU)) {
		dev_err(eth->dev, "IDM ring alignment/32-bit check failed\n");
		return -EINVAL;
	}

	eth->idm_rx_page = devm_kcalloc(eth->dev, ZX_IDM_RX_RING_DEPTH,
					sizeof(*eth->idm_rx_page), GFP_KERNEL);
	eth->idm_rx_dma = devm_kcalloc(eth->dev, ZX_IDM_RX_RING_DEPTH,
				       sizeof(*eth->idm_rx_dma), GFP_KERNEL);
	eth->idm_tx_skb = devm_kcalloc(eth->dev, ZX_IDM_TX_RING_DEPTH,
				       sizeof(*eth->idm_tx_skb), GFP_KERNEL);
	eth->idm_tx_dma = devm_kcalloc(eth->dev, ZX_IDM_TX_RING_DEPTH,
				       sizeof(*eth->idm_tx_dma), GFP_KERNEL);
	eth->idm_tx_len = devm_kcalloc(eth->dev, ZX_IDM_TX_RING_DEPTH,
				       sizeof(*eth->idm_tx_len), GFP_KERNEL);
	eth->idm_tx_mapped = devm_kcalloc(eth->dev, ZX_IDM_TX_RING_DEPTH,
					  sizeof(*eth->idm_tx_mapped),
					  GFP_KERNEL);
	if (!eth->idm_rx_page || !eth->idm_rx_dma ||
	    !eth->idm_tx_skb || !eth->idm_tx_dma ||
	    !eth->idm_tx_len || !eth->idm_tx_mapped)
		return -ENOMEM;

	eth->idm_napi_dev = alloc_netdev_dummy(0);
	if (!eth->idm_napi_dev)
		return -ENOMEM;
	netif_napi_add_weight(eth->idm_napi_dev, &eth->idm_napi,
			      zx_idm_poll, 256);

	{
		struct page_pool_params pp_params = {
			.order = 0,
			.flags = PP_FLAG_DMA_MAP,
			.pool_size = ZX_IDM_RX_RING_DEPTH * 2,
			.nid = NUMA_NO_NODE,
			.dev = eth->dev,
			.napi = &eth->idm_napi,
			.dma_dir = DMA_FROM_DEVICE,
			.max_len = ZX_IDM_BUF_SIZE,
			.offset = ZX_IDM_HEADROOM,
		};

		eth->idm_pool = page_pool_create(&pp_params);
		if (IS_ERR(eth->idm_pool)) {
			ret = PTR_ERR(eth->idm_pool);
			eth->idm_pool = NULL;
			goto err_napi;
		}
	}

	zx_sw_wr(eth, IDM_INT_MASK, 0xffU);
	zx_sw_wr(eth, IDM_CFG18, ZX_IDM_CFG18_VALUE);
	zx_sw_wr(eth, IDM_TIMEOUT, ZX_IDM_TIMEOUT_VALUE);
	zx_sw_wr(eth, IDM_CFG10, ZX_IDM_CFG10_VALUE);

	v = zx_sw_rd(eth, IDM_CTRL);
	zx_sw_wr(eth, IDM_CTRL, (v & 0xfff0ffffU) | 0x000f0000U);
	v = zx_sw_rd(eth, IDM_CTRL);
	zx_sw_wr(eth, IDM_CTRL, (v & 0xf00fffffU) | 0x02000000U);

	memset(eth->idm_rx_ring, 0,
	       ZX_IDM_RX_RING_DEPTH * sizeof(*eth->idm_rx_ring));
	memset(eth->idm_tx_ring, 0,
	       ZX_IDM_TX_RING_DEPTH * sizeof(*eth->idm_tx_ring));

	zx_sw_wr(eth, IDM_RX_BASE, lower_32_bits(eth->idm_rx_pa));
	zx_sw_wr(eth, IDM_TX_BASE, lower_32_bits(eth->idm_tx_pa));

	for (i = 0; i < ZX_IDM_RX_RING_DEPTH; i++) {
		struct page *page;
		dma_addr_t pa;

		page = zx_idm_alloc_rx_buf(eth, &pa);
		if (!page) {
			ret = -ENOMEM;
			goto err_unmap_rx;
		}
		zx_idm_rx_arm_desc(eth, i, page, pa);
		wmb();
		zx_sw_wr(eth, IDM_RX_DOORBELL, 1U << 16);
	}

	wmb();
	zx_sw_wr(eth, IDM_RING_NUM,
	     ((u32)ZX_IDM_TX_RING_DEPTH << 16) | ZX_IDM_RX_RING_DEPTH);

	napi_enable(&eth->idm_napi);
	ret = request_irq(eth->idm_irq, zx_idm_irq, 0, "zx279131-idm", eth);
	if (ret) {
		napi_disable(&eth->idm_napi);
		goto err_unmap_rx;
	}

	irq_set_affinity_and_hint(eth->idm_irq, cpumask_of(cpumask_last(cpu_online_mask)));
	zx_sw_wr(eth, ZX_SW_SBRG_EGRESS(0), 0x31e);
	eth->idm_ready = true;
	zx_sw_wr(eth, IDM_INT_MASK, zx_sw_rd(eth, IDM_INT_MASK) & ~IDM_INT_RX);
	dev_info(eth->dev, "ZX279131 IDM initialized (irq=%d rx=%u tx=%u)\n",
		 eth->idm_irq, ZX_IDM_RX_RING_DEPTH, ZX_IDM_TX_RING_DEPTH);
	return 0;

err_unmap_rx:
	while (--i >= 0) {
		if (eth->idm_rx_page[i]) {
			page_pool_put_full_page(eth->idm_pool,
						eth->idm_rx_page[i], false);
			eth->idm_rx_page[i] = NULL;
		}
	}
	page_pool_destroy(eth->idm_pool);
	eth->idm_pool = NULL;
err_napi:
	netif_napi_del(&eth->idm_napi);
	free_netdev(eth->idm_napi_dev);
	eth->idm_napi_dev = NULL;
	return ret;
}

static void zx_idm_exit(struct zx_eth *eth)
{
	int i;

	if (!eth->idm_ready)
		return;

	eth->idm_ready = false;
	zx_sw_wr(eth, IDM_INT_MASK, 0xffU);
	hrtimer_cancel(&eth->idm_tx_timer);
	napi_disable(&eth->idm_napi);
	irq_set_affinity_and_hint(eth->idm_irq, NULL);
	free_irq(eth->idm_irq, eth);
	netif_napi_del(&eth->idm_napi);

	for (i = 0; i < ZX_IDM_RX_RING_DEPTH; i++) {
		if (!eth->idm_rx_page[i])
			continue;
		page_pool_put_full_page(eth->idm_pool, eth->idm_rx_page[i],
					false);
		eth->idm_rx_page[i] = NULL;
	}

	if (eth->idm_pool) {
		page_pool_destroy(eth->idm_pool);
		eth->idm_pool = NULL;
	}

	for (i = 0; i < ZX_IDM_TX_RING_DEPTH; i++) {
		if (!eth->idm_tx_skb[i])
			continue;
		if (eth->idm_tx_mapped[i]) {
			dma_unmap_single(eth->dev, eth->idm_tx_dma[i],
					 eth->idm_tx_len[i], DMA_TO_DEVICE);
			eth->idm_tx_mapped[i] = 0;
		}
		dev_kfree_skb_any(eth->idm_tx_skb[i]);
		eth->idm_tx_skb[i] = NULL;
	}

	free_netdev(eth->idm_napi_dev);
	eth->idm_napi_dev = NULL;
}

static int __maybe_unused zx279131_idm_xmit(struct zx_eth *eth, struct sk_buff *skb, u8 chan, u8 ssid)
{
	unsigned long flags;
	dma_addr_t pa;
	u16 map_len;
	u32 i, info;
	u8 mapped = 0;

	if (!eth || !eth->idm_ready || !skb || chan > 1 || ssid > 7) {
		if (skb)
			dev_kfree_skb_any(skb);
		return -EINVAL;
	}

	if (skb_put_padto(skb, ZX_IDM_TX_MIN_LEN) != 0) {
		atomic64_inc(&eth->idm_tx_drops);
		return -ENOMEM;
	}

	map_len = skb->len;
	if (unlikely(idm_tx_coherent)) {
		pa = virt_to_phys(skb->data);
		if (unlikely(upper_32_bits(pa))) {
			pa = dma_map_single(eth->dev, skb->data, map_len,
					    DMA_TO_DEVICE);
			mapped = 1;
		}
	} else {
		pa = dma_map_single(eth->dev, skb->data, map_len,
				    DMA_TO_DEVICE);
		mapped = 1;
	}
	if (mapped && dma_mapping_error(eth->dev, pa)) {
		atomic64_inc(&eth->idm_tx_drops);
		dev_kfree_skb_any(skb);
		return -ENOMEM;
	}

	spin_lock_irqsave(&eth->idm_tx_lock, flags);
	if (eth->idm_tx_inflight >= 64U)
		zx_idm_tx_reclaim_locked(eth);

	if (eth->idm_tx_inflight >= ZX_IDM_TX_RING_DEPTH - 1) {
		spin_unlock_irqrestore(&eth->idm_tx_lock, flags);
		if (mapped)
			dma_unmap_single(eth->dev, pa, map_len, DMA_TO_DEVICE);
		atomic64_inc(&eth->idm_tx_drops);
		dev_kfree_skb_any(skb);
		return -ENOSPC;
	}

	i = eth->idm_tx_prod & (ZX_IDM_TX_RING_DEPTH - 1);
	info = (u32)map_len | (((u32)ssid & 0x7U) << 28) | ((u32)chan << 31);
	eth->idm_tx_ring[i].buf_pa = cpu_to_le32(lower_32_bits(pa));
	eth->idm_tx_ring[i].info = cpu_to_le32(info);
	eth->idm_tx_skb[i] = skb;
	eth->idm_tx_dma[i] = pa;
	eth->idm_tx_len[i] = map_len;
	eth->idm_tx_mapped[i] = mapped;
	eth->idm_tx_prod++;
	eth->idm_tx_inflight++;

	wmb();
	zx_sw_wr(eth, IDM_TX_DOORBELL, 1U << 16);

	if (!hrtimer_active(&eth->idm_tx_timer))
		hrtimer_start(&eth->idm_tx_timer,
			      ns_to_ktime(ZX_IDM_TX_TIMER_NS),
			      HRTIMER_MODE_REL);

	spin_unlock_irqrestore(&eth->idm_tx_lock, flags);

	atomic64_inc(&eth->idm_tx_pkts);
	atomic64_add(map_len, &eth->idm_tx_bytes);
	return 0;
}

static void zx279131_idm_set_wifi_dev(struct zx_eth *eth, u8 slot,
			       struct net_device *dev)
{
	if (!eth || slot >= ZX_IDM_WIFI_SLOTS)
		return;
	rcu_assign_pointer(eth->idm_wifi_devs[slot], dev);
}
