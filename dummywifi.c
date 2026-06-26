// dummywifi.c - Advanced Dummy Wi-Fi interface driver with cfg80211, Scan Sim, ICMP Loopback & DebugFS
// Tác giả: Le Minh Tri - MSSV: 20224170
// Tương thích: Linux Kernel 6.x (tested on 6.19.6)
//
// Dự án nâng cấp CV-worthy:
//   1. Cơ chế quản lý virtual interface đúng chuẩn công nghiệp thông qua add/del_virtual_intf
//   2. Hiện thực quét mạng không dây thực tế (Asynchronous Scan Callback) bằng Workqueue
//   3. Trả về danh sách AP ảo (BSS) với SSID "TriLe_AP_20224170" & "Free_Wifi_Guest" khi scan
//   4. Lập trình ICMP Echo Reply Loopback ngay trong driver: ping -I dummywifi0 <IP> sẽ có phản hồi thực sự!
//   5. Giao tiếp User/Kernel thông qua DebugFS (/sys/kernel/debug/dummywifi/) để đổi RSSI & trigger connection events.

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include <linux/utsname.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/debugfs.h>
#include <linux/ip.h>
#include <linux/icmp.h>
#include <net/cfg80211.h>
#include <net/ip.h>

#define AUTHOR_NAME "Le Minh Tri"
#define STUDENT_ID  "20224170"

/* ------------------------------------------------------------------ */
/*  Cấu trúc dữ liệu ảo của interface                                   */
/* ------------------------------------------------------------------ */
struct dummywifi_vif {
    struct wireless_dev wdev;
    struct list_head list;
};

static struct wiphy            *dummywifi_wiphy;
static struct platform_device  *dummywifi_pdev;
static struct wireless_dev     *default_wdev;

/* Quản lý scan bất đồng bộ */
static struct cfg80211_scan_request *current_scan_req;
static struct work_struct            scan_work;
static DEFINE_MUTEX(scan_mutex);

/* DebugFS */
static struct dentry *debugfs_dir;
static s32 sim_rssi = -50;
static u32 client_count = 2;
static char event_buf[64];

/* ------------------------------------------------------------------ */
/*  Bitrates 2.4 GHz - bắt buộc phải có trên kernel 6.x               */
/* ------------------------------------------------------------------ */
static struct ieee80211_rate dummy_rates[] = {
    { .bitrate = 10,  .hw_value = 0 },   /* 1 Mbps   */
    { .bitrate = 20,  .hw_value = 1 },   /* 2 Mbps   */
    { .bitrate = 55,  .hw_value = 2 },   /* 5.5 Mbps */
    { .bitrate = 110, .hw_value = 3 },   /* 11 Mbps  */
    { .bitrate = 60,  .hw_value = 4 },   /* 6 Mbps   */
    { .bitrate = 90,  .hw_value = 5 },   /* 9 Mbps   */
    { .bitrate = 120, .hw_value = 6 },   /* 12 Mbps  */
    { .bitrate = 180, .hw_value = 7 },   /* 18 Mbps  */
    { .bitrate = 240, .hw_value = 8 },   /* 24 Mbps  */
    { .bitrate = 360, .hw_value = 9 },   /* 36 Mbps  */
    { .bitrate = 480, .hw_value = 10 },  /* 48 Mbps  */
    { .bitrate = 540, .hw_value = 11 },  /* 54 Mbps  */
};

static struct ieee80211_channel dummy_channels[] = {
    { .band = NL80211_BAND_2GHZ, .center_freq = 2412, .hw_value = 1,  .max_power = 20 },
    { .band = NL80211_BAND_2GHZ, .center_freq = 2437, .hw_value = 6,  .max_power = 20 },
    { .band = NL80211_BAND_2GHZ, .center_freq = 2462, .hw_value = 11, .max_power = 20 },
};

/* ------------------------------------------------------------------ */
/*  Helper để build gói tin Beacon/Probe Response (IEEE 802.11 IEs)     */
/* ------------------------------------------------------------------ */
static size_t build_ie_ssid(u8 *buf, const char *ssid)
{
    size_t len = strlen(ssid);
    buf[0] = 0; /* Element ID: SSID */
    buf[1] = len;
    memcpy(&buf[2], ssid, len);
    return len + 2;
}

static size_t build_ie_rates(u8 *buf)
{
    buf[0] = 1; /* Element ID: Supported Rates */
    buf[1] = 4; /* Length */
    buf[2] = 0x82; /* 1 Mbps (basic) */
    buf[3] = 0x84; /* 2 Mbps (basic) */
    buf[4] = 0x8b; /* 5.5 Mbps */
    buf[5] = 0x96; /* 11 Mbps */
    return 6;
}

/* ------------------------------------------------------------------ */
/*  Xử lý Packet & ICMP Echo Reply Loopback (Điểm nhấn đồ án)          */
/* ------------------------------------------------------------------ */
static int dummywifi_open(struct net_device *dev)
{
    netif_start_queue(dev);
    pr_info("dummywifi [%s - %s]: interface %s UP\n", AUTHOR_NAME, STUDENT_ID, dev->name);
    return 0;
}

static int dummywifi_stop(struct net_device *dev)
{
    netif_stop_queue(dev);
    pr_info("dummywifi [%s - %s]: interface %s DOWN\n", AUTHOR_NAME, STUDENT_ID, dev->name);
    return 0;
}

static netdev_tx_t dummywifi_xmit(struct sk_buff *skb, struct net_device *dev)
{
    unsigned int len = skb->len;
    struct ethhdr *eth;
    struct iphdr *iph;
    struct icmphdr *icmph;
    u8 tmp_mac[ETH_ALEN];
    __be32 tmp_ip;

    if (skb->len < sizeof(struct ethhdr) + sizeof(struct iphdr))
        goto drop;

    /* Trỏ thủ công dựa trên skb->data để tránh lỗi con trỏ null/invalid */
    eth = (struct ethhdr *)skb->data;
    iph = (struct iphdr *)(skb->data + sizeof(struct ethhdr));

    /* Kiểm tra gói IPv4 */
    if (eth->h_proto == htons(ETH_P_IP)) {
        /* Kiểm tra gói tin ICMP */
        if (iph->protocol == IPPROTO_ICMP) {
            icmph = (struct icmphdr *)((u8 *)iph + (iph->ihl * 4));
            
            /* Nếu là ICMP Echo (Ping Request) */
            if (icmph->type == ICMP_ECHO) {
                /* 1. Tráo địa chỉ MAC nguồn/đích */
                ether_addr_copy(tmp_mac, eth->h_source);
                ether_addr_copy(eth->h_source, eth->h_dest);
                ether_addr_copy(eth->h_dest, tmp_mac);

                /* 2. Tráo địa chỉ IP nguồn/đích */
                tmp_ip = iph->saddr;
                iph->saddr = iph->daddr;
                iph->daddr = tmp_ip;

                /* 3. Chuyển thành Echo Reply */
                icmph->type = ICMP_ECHOREPLY;

                /* 4. Khởi tạo lại Checksums */
                iph->check = 0;
                iph->check = ip_fast_csum((unsigned char *)iph, iph->ihl);

                icmph->checksum = 0;
                icmph->checksum = ip_compute_csum((unsigned char *)icmph, 
                                                  ntohs(iph->tot_len) - (iph->ihl * 4));

                /* 5. Thiết lập metadata và giải phóng socket cũ để quay lại Driver nhận */
                skb_orphan(skb);
                skb->dev = dev;
                skb->protocol = eth_type_trans(skb, dev);
                skb->ip_summed = CHECKSUM_UNNECESSARY;

                /* Đẩy gói tin vào network stack của Linux */
                netif_rx(skb);
                
                dev->stats.rx_packets++;
                dev->stats.rx_bytes += len;
                dev->stats.tx_packets++;
                dev->stats.tx_bytes += len;
                
                pr_info("dummywifi [%s]: Simulated ICMP Echo Reply Loopback for Ping!\n", AUTHOR_NAME);
                return NETDEV_TX_OK;
            }
        }
    }

drop:
    dev_kfree_skb(skb);
    dev->stats.tx_packets++;
    dev->stats.tx_bytes += len;
    return NETDEV_TX_OK;
}

static const struct net_device_ops dummywifi_netdev_ops = {
    .ndo_open        = dummywifi_open,
    .ndo_stop        = dummywifi_stop,
    .ndo_start_xmit  = dummywifi_xmit,
};

/* ------------------------------------------------------------------ */
/*  cfg80211 Virtual Interface Operations                             */
/* ------------------------------------------------------------------ */
static struct wireless_dev *dummywifi_add_virtual_intf(
    struct wiphy *wiphy,
    const char *name,
    unsigned char name_assign_type,
    enum nl80211_iftype type,
    struct vif_params *params)
{
    struct net_device *dev;
    struct dummywifi_vif *vif;
    int err;

    if (type != NL80211_IFTYPE_STATION && type != NL80211_IFTYPE_AP)
        return ERR_PTR(-EOPNOTSUPP);

    dev = alloc_etherdev(sizeof(struct dummywifi_vif));
    if (!dev)
        return ERR_PTR(-ENOMEM);

    vif = netdev_priv(dev);
    vif->wdev.wiphy = wiphy;
    vif->wdev.iftype = type;
    vif->wdev.netdev = dev;

    /* Gán pointer để cfg80211_register_netdevice có thể tham chiếu */
    dev->ieee80211_ptr = &vif->wdev;

    strscpy(dev->name, name, IFNAMSIZ);
    dev->netdev_ops = &dummywifi_netdev_ops;
    dev->needs_free_netdev = true;
    eth_hw_addr_random(dev);

    dev->flags |= IFF_NOARP; /* Bỏ qua phân giải ARP để ping thẳng IP */

    err = cfg80211_register_netdevice(dev);
    if (err) {
        free_netdev(dev);
        return ERR_PTR(err);
    }

    pr_info("dummywifi [%s]: Interface '%s' dynamically registered (type=%d)\n", 
            AUTHOR_NAME, dev->name, type);
    return &vif->wdev;
}

static int dummywifi_del_virtual_intf(struct wiphy *wiphy, struct wireless_dev *wdev)
{
    struct net_device *dev = wdev->netdev;
    
    pr_info("dummywifi [%s]: Removing interface '%s'\n", AUTHOR_NAME, dev->name);
    cfg80211_unregister_netdevice(dev);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Hiện thực Quét Mạng Wi-Fi Bất Đồng Bộ (Scan Simulation)           */
/* ------------------------------------------------------------------ */
static void dummywifi_scan_work(struct work_struct *work)
{
    struct cfg80211_scan_info info = {
        .aborted = false,
    };
    struct cfg80211_scan_request *req;
    u8 ie_buf[128];
    size_t ie_len;
    u8 ap1_bssid[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x01 };
    u8 ap2_bssid[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x02 };

    mutex_lock(&scan_mutex);
    req = current_scan_req;
    if (!req) {
        mutex_unlock(&scan_mutex);
        return;
    }
    current_scan_req = NULL;
    mutex_unlock(&scan_mutex);

    /* 1. AP 1: TriLe_AP_20224170 (Channel 1, RSSI tùy chỉnh từ DebugFS) */
    ie_len = 0;
    ie_len += build_ie_ssid(&ie_buf[ie_len], "TriLe_AP_20224170");
    ie_len += build_ie_rates(&ie_buf[ie_len]);
    
    {
        struct cfg80211_bss *bss1;
        bss1 = cfg80211_inform_bss(dummywifi_wiphy,
                                   &dummy_channels[0],
                                   CFG80211_BSS_FTYPE_BEACON,
                                   ap1_bssid,
                                   0,
                                   0x0411, /* ESS + Privacy capabilities */
                                   100,
                                   ie_buf,
                                   ie_len,
                                   sim_rssi,
                                   GFP_KERNEL);
        if (bss1)
            cfg80211_put_bss(dummywifi_wiphy, bss1);
    }

    /* 2. AP 2: Free_Wifi_Guest (Channel 6, RSSI yếu hơn) */
    ie_len = 0;
    ie_len += build_ie_ssid(&ie_buf[ie_len], "Free_Wifi_Guest");
    ie_len += build_ie_rates(&ie_buf[ie_len]);

    {
        struct cfg80211_bss *bss2;
        bss2 = cfg80211_inform_bss(dummywifi_wiphy,
                                   &dummy_channels[1],
                                   CFG80211_BSS_FTYPE_BEACON,
                                   ap2_bssid,
                                   0,
                                   0x0411,
                                   100,
                                   ie_buf,
                                   ie_len,
                                   sim_rssi - 20, /* Yếu hơn AP 1 */
                                   GFP_KERNEL);
        if (bss2)
            cfg80211_put_bss(dummywifi_wiphy, bss2);
    }

    /* 3. Hoàn tất scan */
    cfg80211_scan_done(req, &info);
    
    pr_info("dummywifi [%s]: Scan completed. Reported 2 simulated APs (RSSI: %d)\n", 
            AUTHOR_NAME, sim_rssi);
}

static int dummywifi_scan(struct wiphy *wiphy, struct cfg80211_scan_request *request)
{
    mutex_lock(&scan_mutex);
    if (current_scan_req) {
        mutex_unlock(&scan_mutex);
        return -EBUSY;
    }
    current_scan_req = request;
    mutex_unlock(&scan_mutex);

    schedule_work(&scan_work);
    pr_info("dummywifi [%s]: Initiating asynchronous scan simulation\n", AUTHOR_NAME);
    return 0;
}

static void dummywifi_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
    struct cfg80211_scan_info info = {
        .aborted = true,
    };
    struct cfg80211_scan_request *req;

    mutex_lock(&scan_mutex);
    req = current_scan_req;
    current_scan_req = NULL;
    mutex_unlock(&scan_mutex);

    if (req) {
        cfg80211_scan_done(req, &info);
        pr_info("dummywifi [%s]: Scan aborted\n", AUTHOR_NAME);
    }
}

static struct cfg80211_ops dummywifi_cfg80211_ops = {
    .add_virtual_intf    = dummywifi_add_virtual_intf,
    .del_virtual_intf    = dummywifi_del_virtual_intf,
    .scan                = dummywifi_scan,
    .abort_scan          = dummywifi_abort_scan,
};

/* ------------------------------------------------------------------ */
/*  User/Kernel Communication: DebugFS Implementation                 */
/* ------------------------------------------------------------------ */
static ssize_t trigger_event_write(struct file *file, const char __user *user_buf,
                                   size_t count, loff_t *ppos)
{
    size_t len = min(count, sizeof(event_buf) - 1);
    
    if (copy_from_user(event_buf, user_buf, len))
        return -EFAULT;
        
    event_buf[len] = '\0';
    
    if (strncasecmp(event_buf, "connect", 7) == 0) {
        client_count++;
        pr_info("dummywifi [%s]: DebugFS event -> Dummy Client connected. Total: %u\n", 
                AUTHOR_NAME, client_count);
    } else if (strncasecmp(event_buf, "disconnect", 10) == 0) {
        if (client_count > 0)
            client_count--;
        pr_info("dummywifi [%s]: DebugFS event -> Dummy Client disconnected. Total: %u\n", 
                AUTHOR_NAME, client_count);
    } else {
        pr_info("dummywifi [%s]: DebugFS event received: %s\n", AUTHOR_NAME, event_buf);
    }
    
    return count;
}

static const struct file_operations trigger_event_fops = {
    .write = trigger_event_write,
    .owner = THIS_MODULE,
};

static void init_debugfs(void)
{
    debugfs_dir = debugfs_create_dir("dummywifi", NULL);
    if (!debugfs_dir) {
        pr_err("dummywifi: Failed to create debugfs directory\n");
        return;
    }
    
    debugfs_create_u32("rssi", 0644, debugfs_dir, (u32 *)&sim_rssi);
    debugfs_create_u32("connected_clients", 0444, debugfs_dir, &client_count);
    debugfs_create_file("trigger_event", 0200, debugfs_dir, NULL, &trigger_event_fops);
    
    pr_info("dummywifi [%s]: DebugFS mounted at /sys/kernel/debug/dummywifi/\n", AUTHOR_NAME);
}

static void cleanup_debugfs(void)
{
    debugfs_remove_recursive(debugfs_dir);
}

/* ------------------------------------------------------------------ */
/*  Module Init & Exit                                                */
/* ------------------------------------------------------------------ */
static int __init dummywifi_init(void)
{
    int err;
    struct ieee80211_supported_band *band;

    pr_info("dummywifi: ==================================================\n");
    pr_info("dummywifi: PROJECT: CV-worthy Dummy Wi-Fi Simulator\n");
    pr_info("dummywifi: Author   : %s\n", AUTHOR_NAME);
    pr_info("dummywifi: MSSV     : %s\n", STUDENT_ID);
    pr_info("dummywifi: Kernel   : %s\n", utsname()->release);
    pr_info("dummywifi: ==================================================\n");

    INIT_WORK(&scan_work, dummywifi_scan_work);

    /* 1. Tạo platform device */
    dummywifi_pdev = platform_device_alloc("dummywifi", 0);
    if (!dummywifi_pdev) {
        pr_err("dummywifi: failed to alloc platform device\n");
        return -ENOMEM;
    }

    err = platform_device_add(dummywifi_pdev);
    if (err) {
        pr_err("dummywifi: failed to add platform device\n");
        platform_device_put(dummywifi_pdev);
        return err;
    }

    /* 2. Tạo wiphy */
    dummywifi_wiphy = wiphy_new(&dummywifi_cfg80211_ops, sizeof(int));
    if (!dummywifi_wiphy) {
        pr_err("dummywifi: failed to allocate wiphy\n");
        err = -ENOMEM;
        goto err_pdev;
    }

    set_wiphy_dev(dummywifi_wiphy, &dummywifi_pdev->dev);

    /* 3. Cấu hình bands */
    band = kzalloc(sizeof(*band), GFP_KERNEL);
    if (!band) {
        err = -ENOMEM;
        goto err_wiphy;
    }

    band->band        = NL80211_BAND_2GHZ;
    band->channels    = dummy_channels;
    band->n_channels  = ARRAY_SIZE(dummy_channels);
    band->bitrates    = dummy_rates;
    band->n_bitrates  = ARRAY_SIZE(dummy_rates);
    dummywifi_wiphy->bands[NL80211_BAND_2GHZ] = band;

    dummywifi_wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_AP);
    dummywifi_wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM; /* RSSI in mBm */

    /* Thiết lập các giới hạn quét (Scan limits) bắt buộc để không bị lỗi EINVAL */
    dummywifi_wiphy->max_scan_ssids = 4;
    dummywifi_wiphy->max_scan_ie_len = 1000;

    /* 4. Đăng ký wiphy */
    err = wiphy_register(dummywifi_wiphy);
    if (err) {
        pr_err("dummywifi: failed to register wiphy (err=%d)\n", err);
        kfree(band);
        goto err_wiphy;
    }

    /* 5. Tự động tạo giao diện mặc định 'dummywifi0' để tiện sử dụng (bọc lock đầy đủ) */
    rtnl_lock();
    wiphy_lock(dummywifi_wiphy);
    default_wdev = dummywifi_add_virtual_intf(dummywifi_wiphy, "dummywifi0", 
                                             NET_NAME_USER, NL80211_IFTYPE_STATION, NULL);
    wiphy_unlock(dummywifi_wiphy);
    rtnl_unlock();

    if (IS_ERR(default_wdev)) {
        pr_warn("dummywifi: failed to auto-create dummywifi0 (err=%ld)\n", PTR_ERR(default_wdev));
        default_wdev = NULL;
    }

    /* 6. Tạo DebugFS */
    init_debugfs();

    return 0;

err_wiphy:
    wiphy_free(dummywifi_wiphy);
err_pdev:
    platform_device_unregister(dummywifi_pdev);
    return err;
}

static void __exit dummywifi_exit(void)
{
    cleanup_debugfs();

    /* Hủy background work */
    cancel_work_sync(&scan_work);

    /* Giải phóng default interface (bọc lock đầy đủ) */
    if (default_wdev) {
        rtnl_lock();
        wiphy_lock(dummywifi_wiphy);
        dummywifi_del_virtual_intf(dummywifi_wiphy, default_wdev);
        wiphy_unlock(dummywifi_wiphy);
        rtnl_unlock();
    }

    /* Hủy đăng ký wiphy */
    wiphy_unregister(dummywifi_wiphy);
    kfree(dummywifi_wiphy->bands[NL80211_BAND_2GHZ]);
    wiphy_free(dummywifi_wiphy);

    /* Hủy platform device */
    platform_device_unregister(dummywifi_pdev);

    pr_info("dummywifi: Unloaded successfully. Bye!\n");
}

module_init(dummywifi_init);
module_exit(dummywifi_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR(AUTHOR_NAME " - " STUDENT_ID);
MODULE_DESCRIPTION("Advanced CV-worthy Dummy Wi-Fi Simulator with Scan, Ping Loopback & DebugFS");
MODULE_ALIAS("platform:dummywifi");
