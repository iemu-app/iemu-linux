// SPDX-License-Identifier: GPL-2.0
/* drivers/net/wireless/virt_wifi.c
 *
 * A fake implementation of cfg80211_ops that can be tacked on to an ethernet
 * net_device to make it appear as a wireless connection.
 *
 * Copyright (C) 2018 Google, Inc.
 *
 * Author: schuffelen@google.com
 */

#include <net/cfg80211.h>
#include <net/netdev_lock.h>
#include <net/rtnetlink.h>
#include <linux/etherdevice.h>
#include <linux/math64.h>
#include <linux/module.h>

static struct wiphy *common_wiphy;

struct virt_wifi_wiphy_priv {
	struct delayed_work scan_result;
	struct cfg80211_scan_request *scan_request;
	bool being_deleted;
};

#define VIRT_WIFI_CHANNEL_2GHZ(freq) {			\
	.band = NL80211_BAND_2GHZ,			\
	.center_freq = (freq),				\
	.hw_value = (freq),				\
	.max_power = 20,				\
}

#define VIRT_WIFI_CHANNEL_5GHZ(freq) {			\
	.band = NL80211_BAND_5GHZ,			\
	.center_freq = (freq),				\
	.hw_value = (freq),				\
	.max_power = 20,				\
}

/*
 * The radio lists the channels of a phone's Wi-Fi chip, so that a supplicant
 * finds a channel its peer was told to use (an Easy Connect URI names 2.4 GHz
 * channel 1 and 5 GHz channel 40). Only the access point is fake, and it
 * stays on 5240 MHz.
 */
static struct ieee80211_channel channels_2ghz[] = {
	VIRT_WIFI_CHANNEL_2GHZ(2412),
	VIRT_WIFI_CHANNEL_2GHZ(2417),
	VIRT_WIFI_CHANNEL_2GHZ(2422),
	VIRT_WIFI_CHANNEL_2GHZ(2427),
	VIRT_WIFI_CHANNEL_2GHZ(2432),
	VIRT_WIFI_CHANNEL_2GHZ(2437),
	VIRT_WIFI_CHANNEL_2GHZ(2442),
	VIRT_WIFI_CHANNEL_2GHZ(2447),
	VIRT_WIFI_CHANNEL_2GHZ(2452),
	VIRT_WIFI_CHANNEL_2GHZ(2457),
	VIRT_WIFI_CHANNEL_2GHZ(2462),
	VIRT_WIFI_CHANNEL_2GHZ(2467),
	VIRT_WIFI_CHANNEL_2GHZ(2472),
};

static struct ieee80211_rate bitrates_2ghz[] = {
	{ .bitrate = 10 },
	{ .bitrate = 20 },
	{ .bitrate = 55 },
	{ .bitrate = 110 },
	{ .bitrate = 60 },
	{ .bitrate = 120 },
	{ .bitrate = 240 },
};

static struct ieee80211_supported_band band_2ghz = {
	.channels = channels_2ghz,
	.bitrates = bitrates_2ghz,
	.band = NL80211_BAND_2GHZ,
	.n_channels = ARRAY_SIZE(channels_2ghz),
	.n_bitrates = ARRAY_SIZE(bitrates_2ghz),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_GRN_FLD |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_DSSSCCK40,
		.ampdu_factor = 0x3,
		.ampdu_density = 0x6,
		.mcs = {
			.rx_mask = {0xff, 0xff},
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static struct ieee80211_channel channels_5ghz[] = {
	VIRT_WIFI_CHANNEL_5GHZ(5180),
	VIRT_WIFI_CHANNEL_5GHZ(5200),
	VIRT_WIFI_CHANNEL_5GHZ(5220),
	VIRT_WIFI_CHANNEL_5GHZ(5240),
	VIRT_WIFI_CHANNEL_5GHZ(5745),
	VIRT_WIFI_CHANNEL_5GHZ(5765),
	VIRT_WIFI_CHANNEL_5GHZ(5785),
	VIRT_WIFI_CHANNEL_5GHZ(5805),
	VIRT_WIFI_CHANNEL_5GHZ(5825),
};

/* The access point's channel: 5240 MHz, the fourth 5 GHz entry. */
#define VIRT_WIFI_BSS_CHANNEL	(&channels_5ghz[3])

static struct ieee80211_rate bitrates_5ghz[] = {
	{ .bitrate = 60 },
	{ .bitrate = 120 },
	{ .bitrate = 240 },
};

#define RX_MCS_MAP (IEEE80211_VHT_MCS_SUPPORT_0_9 << 0 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 2 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 4 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 6 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 8 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 10 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 12 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 14)

#define TX_MCS_MAP (IEEE80211_VHT_MCS_SUPPORT_0_9 << 0 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 2 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 4 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 6 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 8 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 10 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 12 | \
		    IEEE80211_VHT_MCS_SUPPORT_0_9 << 14)

static struct ieee80211_supported_band band_5ghz = {
	.channels = channels_5ghz,
	.bitrates = bitrates_5ghz,
	.band = NL80211_BAND_5GHZ,
	.n_channels = ARRAY_SIZE(channels_5ghz),
	.n_bitrates = ARRAY_SIZE(bitrates_5ghz),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_GRN_FLD |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_DSSSCCK40,
		.ampdu_factor = 0x3,
		.ampdu_density = 0x6,
		.mcs = {
			.rx_mask = {0xff, 0xff},
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
	.vht_cap = {
		.vht_supported = true,
		.cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454 |
		       IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ |
		       IEEE80211_VHT_CAP_RXLDPC |
		       IEEE80211_VHT_CAP_SHORT_GI_80 |
		       IEEE80211_VHT_CAP_SHORT_GI_160 |
		       IEEE80211_VHT_CAP_TXSTBC |
		       IEEE80211_VHT_CAP_RXSTBC_1 |
		       IEEE80211_VHT_CAP_RXSTBC_2 |
		       IEEE80211_VHT_CAP_RXSTBC_3 |
		       IEEE80211_VHT_CAP_RXSTBC_4 |
		       IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK,
		.vht_mcs = {
			.rx_mcs_map = cpu_to_le16(RX_MCS_MAP),
			.tx_mcs_map = cpu_to_le16(TX_MCS_MAP),
		}
	},
};

/* Assigned at module init. Guaranteed locally-administered and unicast. */
static u8 fake_router_bssid[ETH_ALEN] __ro_after_init = {};

#define VIRT_WIFI_SSID "VirtWifi"
#define VIRT_WIFI_SSID_LEN 8

/* Returns the entry with a reference, or NULL if cfg80211 could not add it. */
static struct cfg80211_bss *virt_wifi_get_informed_bss(struct wiphy *wiphy)
{
	u64 tsf = div_u64(ktime_get_boottime_ns(), 1000);
	struct cfg80211_bss *informed_bss;
	static const struct {
		u8 tag;
		u8 len;
		u8 ssid[8] __nonstring;
	} __packed ssid = {
		.tag = WLAN_EID_SSID,
		.len = VIRT_WIFI_SSID_LEN,
		.ssid = VIRT_WIFI_SSID,
	};

	informed_bss = cfg80211_inform_bss(wiphy, VIRT_WIFI_BSS_CHANNEL,
					   CFG80211_BSS_FTYPE_PRESP,
					   fake_router_bssid, tsf,
					   WLAN_CAPABILITY_ESS, 0,
					   (void *)&ssid, sizeof(ssid),
					   DBM_TO_MBM(-50), GFP_KERNEL);
	return informed_bss;
}

static void virt_wifi_inform_bss(struct wiphy *wiphy)
{
	cfg80211_put_bss(wiphy, virt_wifi_get_informed_bss(wiphy));
}

/* Called with the rtnl lock held. */
static int virt_wifi_scan(struct wiphy *wiphy,
			  struct cfg80211_scan_request *request)
{
	struct virt_wifi_wiphy_priv *priv = wiphy_priv(wiphy);

	wiphy_debug(wiphy, "scan\n");

	if (priv->scan_request || priv->being_deleted)
		return -EBUSY;

	priv->scan_request = request;
	schedule_delayed_work(&priv->scan_result, HZ * 2);

	return 0;
}

/* Acquires and releases the rdev BSS lock. */
static void virt_wifi_scan_result(struct work_struct *work)
{
	struct virt_wifi_wiphy_priv *priv =
		container_of(work, struct virt_wifi_wiphy_priv,
			     scan_result.work);
	struct wiphy *wiphy = priv_to_wiphy(priv);
	struct cfg80211_scan_info scan_info = { .aborted = false };

	virt_wifi_inform_bss(wiphy);

	/* Schedules work which acquires and releases the rtnl lock. */
	cfg80211_scan_done(priv->scan_request, &scan_info);
	priv->scan_request = NULL;
}

/* May acquire and release the rdev BSS lock. */
static void virt_wifi_cancel_scan(struct wiphy *wiphy)
{
	struct virt_wifi_wiphy_priv *priv = wiphy_priv(wiphy);

	cancel_delayed_work_sync(&priv->scan_result);
	/* Clean up dangling callbacks if necessary. */
	if (priv->scan_request) {
		struct cfg80211_scan_info scan_info = { .aborted = true };
		/* Schedules work which acquires and releases the rtnl lock. */
		cfg80211_scan_done(priv->scan_request, &scan_info);
		priv->scan_request = NULL;
	}
}

/* The longest time one remain-on-channel request may ask for. */
#define VIRT_WIFI_MAX_ROC_MS	5000

enum virt_wifi_roc_state {
	VIRT_WIFI_ROC_IDLE,
	VIRT_WIFI_ROC_STARTING,	/* requested, not yet reported ready */
	VIRT_WIFI_ROC_ACTIVE,	/* ready; ends when the work runs again */
};

/* A management frame whose transmit status is still to be reported. */
struct virt_wifi_tx_status {
	struct list_head list;
	u64 cookie;
	size_t len;
	u8 buf[];
};

struct virt_wifi_netdev_priv {
	struct delayed_work connect;
	struct net_device *lowerdev;
	struct net_device *upperdev;
	u32 tx_packets;
	u32 tx_failed;
	u32 connect_requested_ssid_len;
	u8 connect_requested_ssid[IEEE80211_MAX_SSID_LEN];
	u8 connect_requested_bss[ETH_ALEN];
	bool is_up;
	bool is_connected;
	bool being_deleted;

	/*
	 * Off-channel operation. There is no peer on any channel: a frame
	 * sent is never acknowledged, and a channel one listens on stays
	 * quiet until the time asked for has gone. offchan_lock guards the
	 * fields below it.
	 */
	spinlock_t offchan_lock;
	struct delayed_work roc;
	struct work_struct tx_status;
	struct list_head tx_pending;
	struct ieee80211_channel *roc_chan;
	unsigned int roc_duration;
	u64 roc_cookie;
	u64 last_cookie;
	enum virt_wifi_roc_state roc_state;
};

/* Called with the rtnl lock held. */
static int virt_wifi_connect(struct wiphy *wiphy, struct net_device *netdev,
			     struct cfg80211_connect_params *sme)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(netdev);
	bool could_schedule;

	if (priv->being_deleted || !priv->is_up)
		return -EBUSY;

	if (!sme->ssid)
		return -EINVAL;

	priv->connect_requested_ssid_len = sme->ssid_len;
	memcpy(priv->connect_requested_ssid, sme->ssid, sme->ssid_len);

	could_schedule = schedule_delayed_work(&priv->connect, HZ * 2);
	if (!could_schedule)
		return -EBUSY;

	if (sme->bssid) {
		ether_addr_copy(priv->connect_requested_bss, sme->bssid);
	} else {
		virt_wifi_inform_bss(wiphy);
		eth_zero_addr(priv->connect_requested_bss);
	}

	wiphy_debug(wiphy, "connect\n");

	return 0;
}

/* Acquires and releases the rdev event lock. */
static void virt_wifi_connect_complete(struct work_struct *work)
{
	struct virt_wifi_netdev_priv *priv =
		container_of(work, struct virt_wifi_netdev_priv, connect.work);
	u8 *requested_bss = priv->connect_requested_bss;
	bool right_addr = ether_addr_equal(requested_bss, fake_router_bssid);
	bool right_ssid = priv->connect_requested_ssid_len == VIRT_WIFI_SSID_LEN &&
			  !memcmp(priv->connect_requested_ssid, VIRT_WIFI_SSID,
				  priv->connect_requested_ssid_len);
	struct cfg80211_bss *bss = NULL;
	u16 status = WLAN_STATUS_SUCCESS;

	if (is_zero_ether_addr(requested_bss))
		requested_bss = NULL;

	/* The network is out of reach while the lower device has no carrier. */
	if (!priv->is_up || (requested_bss && !right_addr) || !right_ssid ||
	    !netif_carrier_ok(priv->lowerdev)) {
		status = WLAN_STATUS_UNSPECIFIED_FAILURE;
	} else {
		struct wiphy *wiphy = priv->upperdev->ieee80211_ptr->wiphy;

		/*
		 * A system suspend lets this work outlive the scan that found
		 * the router, and cfg80211 drops an entry it does not hold
		 * 30 seconds after it was seen, the suspended time included.
		 * Inform it again and report it with the result, so that
		 * cfg80211 holds it from here on. If it cannot be added the
		 * connection fails, and the supplicant tries again.
		 */
		bss = virt_wifi_get_informed_bss(wiphy);
		if (bss)
			priv->is_connected = true;
		else
			status = WLAN_STATUS_UNSPECIFIED_FAILURE;
	}

	/* Schedules an event that acquires the rtnl lock. */
	cfg80211_connect_bss(priv->upperdev,
			     priv->is_connected ? fake_router_bssid : NULL,
			     bss, NULL, 0, NULL, 0, status, GFP_KERNEL,
			     NL80211_TIMEOUT_UNSPECIFIED);
	if (priv->is_connected)
		netif_carrier_on(priv->upperdev);
}

/* May acquire and release the rdev event lock. */
static void virt_wifi_cancel_connect(struct net_device *netdev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(netdev);

	/* If there is work pending, clean up dangling callbacks. */
	if (cancel_delayed_work_sync(&priv->connect)) {
		/* Schedules an event that acquires the rtnl lock. */
		cfg80211_connect_result(priv->upperdev,
					priv->connect_requested_bss, NULL, 0,
					NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE,
					GFP_KERNEL);
	}
}

/* Called with the rtnl lock held. Acquires the rdev event lock. */
static int virt_wifi_disconnect(struct wiphy *wiphy, struct net_device *netdev,
				u16 reason_code)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(netdev);

	if (priv->being_deleted)
		return -EBUSY;

	wiphy_debug(wiphy, "disconnect\n");
	virt_wifi_cancel_connect(netdev);

	cfg80211_disconnected(netdev, reason_code, NULL, 0, true, GFP_KERNEL);
	priv->is_connected = false;
	netif_carrier_off(netdev);

	return 0;
}

/* Called with the rtnl lock held. */
static int virt_wifi_get_station(struct wiphy *wiphy, struct net_device *dev,
				 const u8 *mac, struct station_info *sinfo)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	wiphy_debug(wiphy, "get_station\n");

	if (!priv->is_connected || !ether_addr_equal(mac, fake_router_bssid))
		return -ENOENT;

	sinfo->filled = BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
		BIT_ULL(NL80211_STA_INFO_TX_FAILED) |
		BIT_ULL(NL80211_STA_INFO_SIGNAL) |
		BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
	sinfo->tx_packets = priv->tx_packets;
	sinfo->tx_failed = priv->tx_failed;
	/* For CFG80211_SIGNAL_TYPE_MBM, value is expressed in _dBm_ */
	sinfo->signal = -50;
	sinfo->txrate = (struct rate_info) {
		.legacy = 10, /* units are 100kbit/s */
	};
	return 0;
}

/* Called with the rtnl lock held. */
static int virt_wifi_dump_station(struct wiphy *wiphy, struct net_device *dev,
				  int idx, u8 *mac, struct station_info *sinfo)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	wiphy_debug(wiphy, "dump_station\n");

	if (idx != 0 || !priv->is_connected)
		return -ENOENT;

	ether_addr_copy(mac, fake_router_bssid);
	return virt_wifi_get_station(wiphy, dev, fake_router_bssid, sinfo);
}

static struct virt_wifi_netdev_priv *virt_wifi_wdev_priv(struct wireless_dev *wdev)
{
	return wdev->netdev ? netdev_priv(wdev->netdev) : NULL;
}

/*
 * Reports the channel ready, then expired. Acquires and releases no cfg80211
 * lock: both events are only sent.
 */
static void virt_wifi_roc_work(struct work_struct *work)
{
	struct virt_wifi_netdev_priv *priv =
		container_of(work, struct virt_wifi_netdev_priv, roc.work);
	struct wireless_dev *wdev = priv->upperdev->ieee80211_ptr;
	struct ieee80211_channel *chan;
	unsigned int duration;
	u64 cookie;

	spin_lock_bh(&priv->offchan_lock);
	chan = priv->roc_chan;
	duration = priv->roc_duration;
	cookie = priv->roc_cookie;
	switch (priv->roc_state) {
	case VIRT_WIFI_ROC_STARTING:
		priv->roc_state = VIRT_WIFI_ROC_ACTIVE;
		spin_unlock_bh(&priv->offchan_lock);
		cfg80211_ready_on_channel(wdev, cookie, chan, duration,
					  GFP_KERNEL);
		schedule_delayed_work(&priv->roc, msecs_to_jiffies(duration));
		break;
	case VIRT_WIFI_ROC_ACTIVE:
		priv->roc_state = VIRT_WIFI_ROC_IDLE;
		priv->roc_chan = NULL;
		spin_unlock_bh(&priv->offchan_lock);
		cfg80211_remain_on_channel_expired(wdev, cookie, chan,
						   GFP_KERNEL);
		break;
	default:
		spin_unlock_bh(&priv->offchan_lock);
	}
}

/*
 * Ends the remain-on-channel request, only the one with this cookie unless it
 * is zero, and reports it expired, as the cancellation of a request does.
 * Acquires and releases no cfg80211 lock.
 */
static int virt_wifi_cancel_roc(struct virt_wifi_netdev_priv *priv, u64 cookie)
{
	struct ieee80211_channel *chan;

	spin_lock_bh(&priv->offchan_lock);
	if (priv->roc_state == VIRT_WIFI_ROC_IDLE ||
	    (cookie && priv->roc_cookie != cookie)) {
		spin_unlock_bh(&priv->offchan_lock);
		return -ENOENT;
	}
	cookie = priv->roc_cookie;
	chan = priv->roc_chan;
	priv->roc_state = VIRT_WIFI_ROC_IDLE;
	priv->roc_chan = NULL;
	spin_unlock_bh(&priv->offchan_lock);

	cancel_delayed_work_sync(&priv->roc);
	cfg80211_remain_on_channel_expired(priv->upperdev->ieee80211_ptr,
					   cookie, chan, GFP_KERNEL);
	return 0;
}

/* Reports every queued frame as not acknowledged: nobody is listening. */
static void virt_wifi_tx_status_work(struct work_struct *work)
{
	struct virt_wifi_netdev_priv *priv =
		container_of(work, struct virt_wifi_netdev_priv, tx_status);
	struct virt_wifi_tx_status *status;

	for (;;) {
		spin_lock_bh(&priv->offchan_lock);
		status = list_first_entry_or_null(&priv->tx_pending,
						  struct virt_wifi_tx_status,
						  list);
		if (status)
			list_del(&status->list);
		spin_unlock_bh(&priv->offchan_lock);
		if (!status)
			return;

		cfg80211_mgmt_tx_status(priv->upperdev->ieee80211_ptr,
					status->cookie, status->buf,
					status->len, false, GFP_KERNEL);
		kfree(status);
	}
}

/*
 * Ends the remain-on-channel request and drops the frames not yet reported.
 * The interface is down or going away, and no new request can start.
 */
static void virt_wifi_cancel_offchannel(struct net_device *netdev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(netdev);
	struct virt_wifi_tx_status *status, *next;
	LIST_HEAD(dropped);

	virt_wifi_cancel_roc(priv, 0);
	cancel_work_sync(&priv->tx_status);

	spin_lock_bh(&priv->offchan_lock);
	list_splice_init(&priv->tx_pending, &dropped);
	spin_unlock_bh(&priv->offchan_lock);
	list_for_each_entry_safe(status, next, &dropped, list)
		kfree(status);
}

/* Called with the rtnl lock held. */
static int virt_wifi_remain_on_channel(struct wiphy *wiphy,
				       struct wireless_dev *wdev,
				       struct ieee80211_channel *chan,
				       unsigned int duration, u64 *cookie)
{
	struct virt_wifi_netdev_priv *priv = virt_wifi_wdev_priv(wdev);

	wiphy_debug(wiphy, "remain_on_channel %u MHz %u ms\n",
		    chan->center_freq, duration);

	if (!priv || priv->being_deleted || !priv->is_up)
		return -ENETDOWN;

	spin_lock_bh(&priv->offchan_lock);
	if (priv->roc_state != VIRT_WIFI_ROC_IDLE) {
		spin_unlock_bh(&priv->offchan_lock);
		return -EBUSY;
	}
	priv->roc_state = VIRT_WIFI_ROC_STARTING;
	priv->roc_chan = chan;
	priv->roc_duration = duration;
	priv->roc_cookie = ++priv->last_cookie;
	*cookie = priv->roc_cookie;
	spin_unlock_bh(&priv->offchan_lock);

	/* The channel is ready once the request has returned its cookie. */
	schedule_delayed_work(&priv->roc, 0);
	return 0;
}

/* Called with the rtnl lock held. */
static int virt_wifi_cancel_remain_on_channel(struct wiphy *wiphy,
					      struct wireless_dev *wdev,
					      u64 cookie)
{
	struct virt_wifi_netdev_priv *priv = virt_wifi_wdev_priv(wdev);

	wiphy_debug(wiphy, "cancel_remain_on_channel\n");

	if (!priv || !cookie)
		return -ENOENT;
	return virt_wifi_cancel_roc(priv, cookie);
}

/* Called with the rtnl lock held. */
static int virt_wifi_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
			     struct cfg80211_mgmt_tx_params *params,
			     u64 *cookie)
{
	struct virt_wifi_netdev_priv *priv = virt_wifi_wdev_priv(wdev);
	struct virt_wifi_tx_status *status = NULL;

	wiphy_debug(wiphy, "mgmt_tx %zu bytes\n", params->len);

	if (!priv || priv->being_deleted || !priv->is_up)
		return -ENETDOWN;

	if (!params->dont_wait_for_ack) {
		status = kmalloc(struct_size(status, buf, params->len),
				 GFP_KERNEL);
		if (!status)
			return -ENOMEM;
		status->len = params->len;
		memcpy(status->buf, params->buf, params->len);
	}

	spin_lock_bh(&priv->offchan_lock);
	*cookie = ++priv->last_cookie;
	if (status) {
		status->cookie = *cookie;
		list_add_tail(&status->list, &priv->tx_pending);
	}
	spin_unlock_bh(&priv->offchan_lock);

	if (status)
		schedule_work(&priv->tx_status);
	return 0;
}

/* Called with the rtnl lock held. */
static int virt_wifi_mgmt_tx_cancel_wait(struct wiphy *wiphy,
					 struct wireless_dev *wdev, u64 cookie)
{
	/* The radio never stays on a channel to wait for an answer. */
	return 0;
}

static const struct ieee80211_txrx_stypes
virt_wifi_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_STATION] = {
		.tx = BIT(IEEE80211_STYPE_ACTION >> 4),
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

#ifdef CONFIG_PM
/*
 * The station stays joined while the guest sleeps, as a phone's Wi-Fi does.
 * cfg80211 leaves every network at suspend unless wake-on-WLAN is configured,
 * so the radio offers waking on any activity and has it on from the start.
 * Nothing here wakes the guest: the lower device's frames end a suspend the
 * guest started itself, and only the host ends one it asked for. User space
 * may turn the configuration off, which brings the leave back.
 */
static const struct wiphy_wowlan_support virt_wifi_wowlan_support = {
	.flags = WIPHY_WOWLAN_ANY,
};

/*
 * Turns the configuration on for a registered wiphy. wiphy_unregister() frees
 * it, and wiphy_register() calls that itself when it fails late, so it is
 * installed only once registration has succeeded and no error path of ours
 * frees it. If the allocation fails the station leaves its network at a
 * suspend, as it did before.
 */
static void virt_wifi_keep_station_joined(struct wiphy *wiphy)
{
	struct cfg80211_wowlan *wowlan;

	wowlan = kzalloc(sizeof(*wowlan), GFP_KERNEL);
	if (!wowlan) {
		wiphy_warn(wiphy,
			   "the station will not stay joined through a suspend\n");
		return;
	}
	wowlan->any = true;

	wiphy_lock(wiphy);
	/* User space may have configured it already: keep what it chose. */
	if (wiphy->wowlan_config)
		kfree(wowlan);
	else
		wiphy->wowlan_config = wowlan;
	wiphy_unlock(wiphy);
}
#else
static inline void virt_wifi_keep_station_joined(struct wiphy *wiphy)
{
}
#endif

static const struct cfg80211_ops virt_wifi_cfg80211_ops = {
	.scan = virt_wifi_scan,

	.connect = virt_wifi_connect,
	.disconnect = virt_wifi_disconnect,

	.get_station = virt_wifi_get_station,
	.dump_station = virt_wifi_dump_station,

	.remain_on_channel = virt_wifi_remain_on_channel,
	.cancel_remain_on_channel = virt_wifi_cancel_remain_on_channel,
	.mgmt_tx = virt_wifi_mgmt_tx,
	.mgmt_tx_cancel_wait = virt_wifi_mgmt_tx_cancel_wait,
};

/* Acquires and releases the rtnl lock. */
static struct wiphy *virt_wifi_make_wiphy(void)
{
	struct wiphy *wiphy;
	struct virt_wifi_wiphy_priv *priv;
	int err;

	wiphy = wiphy_new(&virt_wifi_cfg80211_ops, sizeof(*priv));

	if (!wiphy)
		return NULL;

	wiphy->max_scan_ssids = 4;
	wiphy->max_scan_ie_len = 1000;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;

	wiphy->bands[NL80211_BAND_2GHZ] = &band_2ghz;
	wiphy->bands[NL80211_BAND_5GHZ] = &band_5ghz;
	wiphy->bands[NL80211_BAND_60GHZ] = NULL;

	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);

	/*
	 * A supplicant listens on, and sends frames on, channels other than
	 * the one it is connected to (Easy Connect, ANQP). Nobody answers.
	 */
	wiphy->flags |= WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL | WIPHY_FLAG_OFFCHAN_TX;
	wiphy->max_remain_on_channel_duration = VIRT_WIFI_MAX_ROC_MS;
	wiphy->mgmt_stypes = virt_wifi_mgmt_stypes;
#ifdef CONFIG_PM
	wiphy->wowlan = &virt_wifi_wowlan_support;
#endif

	priv = wiphy_priv(wiphy);
	priv->being_deleted = false;
	priv->scan_request = NULL;
	INIT_DELAYED_WORK(&priv->scan_result, virt_wifi_scan_result);

	err = wiphy_register(wiphy);
	if (err < 0) {
		wiphy_free(wiphy);
		return NULL;
	}

	virt_wifi_keep_station_joined(wiphy);
	return wiphy;
}

/* Acquires and releases the rtnl lock. */
static void virt_wifi_destroy_wiphy(struct wiphy *wiphy)
{
	struct virt_wifi_wiphy_priv *priv;

	WARN(!wiphy, "%s called with null wiphy", __func__);
	if (!wiphy)
		return;

	priv = wiphy_priv(wiphy);
	priv->being_deleted = true;
	virt_wifi_cancel_scan(wiphy);

	if (wiphy->registered)
		wiphy_unregister(wiphy);
	wiphy_free(wiphy);
}

/* Enters and exits a RCU-bh critical section. */
static netdev_tx_t virt_wifi_start_xmit(struct sk_buff *skb,
					struct net_device *dev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	priv->tx_packets++;
	if (!priv->is_connected) {
		priv->tx_failed++;
		dev_kfree_skb_any(skb);
		return NET_XMIT_DROP;
	}

	skb->dev = priv->lowerdev;
	return dev_queue_xmit(skb);
}

/* Called with rtnl lock held. */
static int virt_wifi_net_device_open(struct net_device *dev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);
	int err;

	/* The stack passes a change of these flags on only while we are up. */
	if (dev->flags & IFF_ALLMULTI) {
		err = dev_set_allmulti(priv->lowerdev, 1);
		if (err < 0)
			return err;
	}
	if (dev->flags & IFF_PROMISC) {
		err = dev_set_promiscuity(priv->lowerdev, 1);
		if (err < 0)
			goto clear_allmulti;
	}

	priv->is_up = true;
	return 0;

clear_allmulti:
	if (dev->flags & IFF_ALLMULTI)
		dev_set_allmulti(priv->lowerdev, -1);
	return err;
}

/* Called with rtnl lock held. */
static int virt_wifi_net_device_stop(struct net_device *dev)
{
	struct virt_wifi_netdev_priv *n_priv = netdev_priv(dev);

	n_priv->is_up = false;

	/* Leave the lower device's filters as they were before we opened. */
	dev_uc_unsync(n_priv->lowerdev, dev);
	dev_mc_unsync(n_priv->lowerdev, dev);
	if (dev->flags & IFF_ALLMULTI)
		dev_set_allmulti(n_priv->lowerdev, -1);
	if (dev->flags & IFF_PROMISC)
		dev_set_promiscuity(n_priv->lowerdev, -1);

	if (!dev->ieee80211_ptr)
		return 0;

	virt_wifi_cancel_scan(dev->ieee80211_ptr->wiphy);
	virt_wifi_cancel_connect(dev);
	virt_wifi_cancel_offchannel(dev);
	netif_carrier_off(dev);

	return 0;
}

static int virt_wifi_net_device_get_iflink(const struct net_device *dev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	return READ_ONCE(priv->lowerdev->ifindex);
}

/*
 * The lower device receives for this one, and a macvlan delivers a multicast
 * frame only to the groups its own filter lists, so the groups and addresses
 * this interface listens for have to reach it. Called with the address list
 * lock held.
 */
static void virt_wifi_set_rx_mode(struct net_device *dev)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	dev_uc_sync(priv->lowerdev, dev);
	dev_mc_sync(priv->lowerdev, dev);
}

static void virt_wifi_change_rx_flags(struct net_device *dev, int change)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	if (change & IFF_ALLMULTI)
		dev_set_allmulti(priv->lowerdev,
				 dev->flags & IFF_ALLMULTI ? 1 : -1);
	if (change & IFF_PROMISC)
		dev_set_promiscuity(priv->lowerdev,
				    dev->flags & IFF_PROMISC ? 1 : -1);
}

/* A virt_wifi device transmits through its lower device, so the two take
 * their transmit locks one inside the other. Give this device classes of
 * its own, as macvlan does, so that lockdep does not take that for the
 * same lock twice.
 */
static int virt_wifi_net_device_init(struct net_device *dev)
{
	netdev_lockdep_set_classes(dev);
	return 0;
}

static const struct net_device_ops virt_wifi_ops = {
	.ndo_init	= virt_wifi_net_device_init,
	.ndo_start_xmit = virt_wifi_start_xmit,
	.ndo_open	= virt_wifi_net_device_open,
	.ndo_stop	= virt_wifi_net_device_stop,
	.ndo_get_iflink = virt_wifi_net_device_get_iflink,
	.ndo_set_rx_mode = virt_wifi_set_rx_mode,
	.ndo_change_rx_flags = virt_wifi_change_rx_flags,
};

/* Invoked as part of rtnl lock release. */
static void virt_wifi_net_device_destructor(struct net_device *dev)
{
	/* Delayed past dellink to allow nl80211 to react to the device being
	 * deleted.
	 */
	kfree(dev->ieee80211_ptr);
	dev->ieee80211_ptr = NULL;
}

/* No lock interaction. */
static void virt_wifi_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &virt_wifi_ops;
	dev->needs_free_netdev  = true;
}

/* Called in a RCU read critical section from netif_receive_skb */
static rx_handler_result_t virt_wifi_rx_handler(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct virt_wifi_netdev_priv *priv =
		rcu_dereference(skb->dev->rx_handler_data);

	if (!priv->is_connected)
		return RX_HANDLER_PASS;

	/* GFP_ATOMIC because this is a packet interrupt handler. */
	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb) {
		dev_err(&priv->upperdev->dev, "can't skb_share_check\n");
		return RX_HANDLER_CONSUMED;
	}

	*pskb = skb;
	skb->dev = priv->upperdev;
	skb->pkt_type = PACKET_HOST;
	return RX_HANDLER_ANOTHER;
}

/* Called with rtnl lock held. */
static int virt_wifi_newlink(struct net_device *dev,
			     struct rtnl_newlink_params *params,
			     struct netlink_ext_ack *extack)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);
	struct net *link_net = rtnl_newlink_link_net(params);
	struct nlattr **tb = params->tb;
	int err;

	if (!tb[IFLA_LINK])
		return -EINVAL;

	netif_carrier_off(dev);

	priv->upperdev = dev;
	spin_lock_init(&priv->offchan_lock);
	INIT_DELAYED_WORK(&priv->roc, virt_wifi_roc_work);
	INIT_WORK(&priv->tx_status, virt_wifi_tx_status_work);
	INIT_LIST_HEAD(&priv->tx_pending);
	priv->lowerdev = __dev_get_by_index(link_net,
					    nla_get_u32(tb[IFLA_LINK]));

	if (!priv->lowerdev)
		return -ENODEV;
	if (!tb[IFLA_MTU])
		dev->mtu = priv->lowerdev->mtu;
	else if (dev->mtu > priv->lowerdev->mtu)
		return -EINVAL;

	err = netdev_rx_handler_register(priv->lowerdev, virt_wifi_rx_handler,
					 priv);
	if (err) {
		dev_err(&priv->lowerdev->dev,
			"can't netdev_rx_handler_register: %d\n", err);
		return err;
	}

	eth_hw_addr_inherit(dev, priv->lowerdev);

	dev->ieee80211_ptr = kzalloc(sizeof(*dev->ieee80211_ptr), GFP_KERNEL);

	if (!dev->ieee80211_ptr) {
		err = -ENOMEM;
		goto remove_handler;
	}

	dev->ieee80211_ptr->iftype = NL80211_IFTYPE_STATION;
	dev->ieee80211_ptr->wiphy = common_wiphy;

	err = register_netdevice(dev);
	if (err) {
		dev_err(&priv->lowerdev->dev, "can't register_netdevice: %d\n",
			err);
		goto free_wireless_dev;
	}

	err = netdev_upper_dev_link(priv->lowerdev, dev, extack);
	if (err) {
		dev_err(&priv->lowerdev->dev, "can't netdev_upper_dev_link: %d\n",
			err);
		goto unregister_netdev;
	}

	netif_stacked_transfer_operstate(priv->lowerdev, dev);

	dev->priv_destructor = virt_wifi_net_device_destructor;
	priv->being_deleted = false;
	priv->is_connected = false;
	priv->is_up = false;
	INIT_DELAYED_WORK(&priv->connect, virt_wifi_connect_complete);
	__module_get(THIS_MODULE);

	return 0;
unregister_netdev:
	unregister_netdevice(dev);
free_wireless_dev:
	kfree(dev->ieee80211_ptr);
	dev->ieee80211_ptr = NULL;
remove_handler:
	netdev_rx_handler_unregister(priv->lowerdev);

	return err;
}

/* Called with rtnl lock held. */
static void virt_wifi_dellink(struct net_device *dev,
			      struct list_head *head)
{
	struct virt_wifi_netdev_priv *priv = netdev_priv(dev);

	if (dev->ieee80211_ptr)
		virt_wifi_cancel_scan(dev->ieee80211_ptr->wiphy);

	priv->being_deleted = true;
	virt_wifi_cancel_connect(dev);
	if (dev->ieee80211_ptr)
		virt_wifi_cancel_offchannel(dev);
	netif_carrier_off(dev);

	netdev_rx_handler_unregister(priv->lowerdev);
	netdev_upper_dev_unlink(priv->lowerdev, dev);

	unregister_netdevice_queue(dev, head);
	module_put(THIS_MODULE);

	/* Deleting the wiphy is handled in the module destructor. */
}

static struct rtnl_link_ops virt_wifi_link_ops = {
	.kind		= "virt_wifi",
	.setup		= virt_wifi_setup,
	.newlink	= virt_wifi_newlink,
	.dellink	= virt_wifi_dellink,
	.priv_size	= sizeof(struct virt_wifi_netdev_priv),
};

static bool netif_is_virt_wifi_dev(const struct net_device *dev)
{
	return rcu_access_pointer(dev->rx_handler) == virt_wifi_rx_handler;
}

static int virt_wifi_event(struct notifier_block *this, unsigned long event,
			   void *ptr)
{
	struct net_device *lower_dev = netdev_notifier_info_to_dev(ptr);
	struct virt_wifi_netdev_priv *priv;
	struct net_device *upper_dev;
	LIST_HEAD(list_kill);

	if (!netif_is_virt_wifi_dev(lower_dev))
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_UNREGISTER:
		priv = rtnl_dereference(lower_dev->rx_handler_data);
		if (!priv)
			return NOTIFY_DONE;

		upper_dev = priv->upperdev;

		upper_dev->rtnl_link_ops->dellink(upper_dev, &list_kill);
		unregister_netdevice_many(&list_kill);
		break;
	case NETDEV_CHANGE:
		/*
		 * A lower device that loses its carrier takes the network away,
		 * as an access point that deauthenticates its stations does: the
		 * station is disconnected, and its supplicant connects again once
		 * the carrier is back.
		 */
		priv = rtnl_dereference(lower_dev->rx_handler_data);
		if (!priv || priv->being_deleted || netif_carrier_ok(lower_dev))
			return NOTIFY_DONE;
		virt_wifi_cancel_connect(priv->upperdev);
		if (priv->is_connected) {
			priv->is_connected = false;
			cfg80211_disconnected(priv->upperdev,
					      WLAN_REASON_DEAUTH_LEAVING, NULL,
					      0, false, GFP_KERNEL);
			netif_carrier_off(priv->upperdev);
		}
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block virt_wifi_notifier = {
	.notifier_call = virt_wifi_event,
};

/* Acquires and releases the rtnl lock. */
static int __init virt_wifi_init_module(void)
{
	int err;

	/* Guaranteed to be locally-administered and not multicast. */
	eth_random_addr(fake_router_bssid);

	err = register_netdevice_notifier(&virt_wifi_notifier);
	if (err)
		return err;

	err = -ENOMEM;
	common_wiphy = virt_wifi_make_wiphy();
	if (!common_wiphy)
		goto notifier;

	err = rtnl_link_register(&virt_wifi_link_ops);
	if (err)
		goto destroy_wiphy;

	return 0;

destroy_wiphy:
	virt_wifi_destroy_wiphy(common_wiphy);
notifier:
	unregister_netdevice_notifier(&virt_wifi_notifier);
	return err;
}

/* Acquires and releases the rtnl lock. */
static void __exit virt_wifi_cleanup_module(void)
{
	/* Will delete any devices that depend on the wiphy. */
	rtnl_link_unregister(&virt_wifi_link_ops);
	virt_wifi_destroy_wiphy(common_wiphy);
	unregister_netdevice_notifier(&virt_wifi_notifier);
}

module_init(virt_wifi_init_module);
module_exit(virt_wifi_cleanup_module);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Cody Schuffelen <schuffelen@google.com>");
MODULE_DESCRIPTION("Driver for a wireless wrapper of ethernet devices");
MODULE_ALIAS_RTNL_LINK("virt_wifi");
