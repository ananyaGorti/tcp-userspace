#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <getopt.h>
#include <inttypes.h>
#include <arpa/inet.h>

#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_ether.h>
#include <rte_arp.h>
#include <rte_cycles.h>
#include <rte_malloc.h>
#include <rte_branch_prediction.h>

#define NB_MBUF 8192
#define MBUF_CACHE 256
#define RX_DESC 1024
#define TX_DESC 1024
#define BURST_SIZE 32


static struct rte_mempool *pktmbuf_pool;
static struct rte_eth_dev_tx_buffer *txbuf;

static uint16_t port_id;
static struct rte_ether_addr local_mac;
static rte_be32_t local_ip;

static uint64_t tsc_hz;

static volatile bool force_quit;

static struct {
    uint64_t rx_pkts, tx_pkts;
} stats;

static inline void tx_enqueue(struct rte_mbuf *m)
{
    stats.tx_pkts++;
    rte_eth_tx_buffer(port_id, 0, txbuf, m);
}



static void handle_arp(struct rte_mbuf *m)
{
    struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
    struct rte_arp_hdr *arp = (struct rte_arp_hdr *)(eth + 1);

    if (rte_pktmbuf_data_len(m) < sizeof(*eth) + sizeof(*arp))
        return;

    if (arp->arp_opcode != rte_cpu_to_be_16(RTE_ARP_OP_REQUEST))
        return;

    if (arp->arp_data.arp_tip != local_ip)
        return;

    struct rte_mbuf *r = rte_pktmbuf_alloc(pktmbuf_pool);
    if (unlikely(!r))
        return;

    uint8_t *p = (uint8_t *)rte_pktmbuf_append(r, sizeof(*eth) + sizeof(*arp));
    if (unlikely(!p)) {
        rte_pktmbuf_free(r);
        return;
    }

    struct rte_ether_hdr *re = (struct rte_ether_hdr *)p;
    rte_ether_addr_copy(&arp->arp_data.arp_sha, &re->dst_addr);
    rte_ether_addr_copy(&local_mac, &re->src_addr);
    re->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_ARP);

    struct rte_arp_hdr *ra = (struct rte_arp_hdr *)(re + 1);
    ra->arp_hardware = rte_cpu_to_be_16(RTE_ARP_HRD_ETHER);
    ra->arp_protocol = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);
    ra->arp_hlen = RTE_ETHER_ADDR_LEN;
    ra->arp_plen = 4;
    ra->arp_opcode = rte_cpu_to_be_16(RTE_ARP_OP_REPLY);
    rte_ether_addr_copy(&local_mac, &ra->arp_data.arp_sha);
    ra->arp_data.arp_sip = local_ip;
    rte_ether_addr_copy(&arp->arp_data.arp_sha, &ra->arp_data.arp_tha);
    ra->arp_data.arp_tip = arp->arp_data.arp_sip;

    tx_enqueue(r);
}



static void handle_pkt(struct rte_mbuf *m)
{
    if (unlikely(rte_pktmbuf_data_len(m) < sizeof(struct rte_ether_hdr)))
        goto out;

    struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);

    if (eth->ether_type == rte_cpu_to_be_16(RTE_ETHER_TYPE_ARP))
        handle_arp(m);

out:
    rte_pktmbuf_free(m);
}

static void port_init(void)
{
    struct rte_eth_conf conf;
    memset(&conf, 0, sizeof(conf));

    struct rte_eth_dev_info info;
    int ret = rte_eth_dev_info_get(port_id, &info);
    if (ret != 0)
        rte_exit(EXIT_FAILURE, "dev_info_get failed: %d\n", ret);

    ret = rte_eth_dev_configure(port_id, 1, 1, &conf);
    if (ret != 0)
        rte_exit(EXIT_FAILURE, "dev_configure failed: %d\n", ret);

    uint16_t nb_rx = RX_DESC, nb_tx = TX_DESC;
    ret = rte_eth_dev_adjust_nb_rx_tx_desc(port_id, &nb_rx, &nb_tx);
    if (ret != 0)
        rte_exit(EXIT_FAILURE, "adjust_nb_desc failed: %d\n", ret);

    int socket = rte_eth_dev_socket_id(port_id);
    ret = rte_eth_rx_queue_setup(port_id, 0, nb_rx, socket, NULL, pktmbuf_pool);
    if (ret < 0)
        rte_exit(EXIT_FAILURE, "rx_queue_setup failed: %d\n", ret);

    struct rte_eth_txconf txconf = info.default_txconf;
    ret = rte_eth_tx_queue_setup(port_id, 0, nb_tx, socket, &txconf);
    if (ret < 0)
        rte_exit(EXIT_FAILURE, "tx_queue_setup failed: %d\n", ret);

    ret = rte_eth_dev_start(port_id);
    if (ret < 0)
        rte_exit(EXIT_FAILURE, "dev_start failed: %d\n", ret);

    ret = rte_eth_macaddr_get(port_id, &local_mac);
    if (ret != 0)
        rte_exit(EXIT_FAILURE, "macaddr_get failed: %d\n", ret);
}

static void sig_handler(int signum)
{
    (void)signum;
    force_quit = true;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s <EAL args> -- --ip <local IPv4 of DPDK ENI>\n",
        prog);
    exit(EXIT_FAILURE);
}

int main(int argc, char **argv)
{
    int ret = rte_eal_init(argc, argv);
    if (ret < 0)
        rte_exit(EXIT_FAILURE, "EAL init failed\n");
    argc -= ret;
    argv += ret;

    static const struct option lopts[] = {
        { "ip",   required_argument, NULL, 'i' },
        { NULL, 0, NULL, 0 }
    };
    int opt;
    bool have_ip = false;
    while ((opt = getopt_long(argc, argv, "i:", lopts, NULL)) != -1) {
        switch (opt) {
        case 'i': {
            struct in_addr a;
            if (inet_pton(AF_INET, optarg, &a) != 1)
                usage(argv[0]);
            local_ip = a.s_addr; 
            have_ip = true;
            break;
        }
        default:
            usage(argv[0]);
        }
    }
    if (!have_ip)
        usage(argv[0]);

    if (rte_eth_dev_count_avail() == 0)
        rte_exit(EXIT_FAILURE,
                 "no DPDK ports found\n");
    port_id = 0;

    pktmbuf_pool = rte_pktmbuf_pool_create("mbuf_pool", NB_MBUF, MBUF_CACHE, 0, RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
    if (!pktmbuf_pool)
        rte_exit(EXIT_FAILURE, "mbuf pool alloc failed\n");

    txbuf = rte_zmalloc_socket("txbuf", RTE_ETH_TX_BUFFER_SIZE(BURST_SIZE), 0, rte_socket_id());
    if (!txbuf)
        rte_exit(EXIT_FAILURE, "tx buffer alloc failed\n");
    rte_eth_tx_buffer_init(txbuf, BURST_SIZE);

    port_init();

    tsc_hz = rte_get_tsc_hz();

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    char ipstr[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &local_ip, ipstr, sizeof(ipstr));
    printf("ip=%s mac=" RTE_ETHER_ADDR_PRT_FMT "\n",
           ipstr, RTE_ETHER_ADDR_BYTES(&local_mac));
    printf("polling\n");

    struct rte_mbuf *bufs[BURST_SIZE];
    while (!force_quit) {
        uint16_t n = rte_eth_rx_burst(port_id, 0, bufs, BURST_SIZE);

        for (uint16_t i = 0; i < n; i++) {
            if (i + 1 < n)
                rte_prefetch0(rte_pktmbuf_mtod(bufs[i + 1], void *));
            stats.rx_pkts++;
            handle_pkt(bufs[i]);
        }

        rte_eth_tx_buffer_flush(port_id, 0, txbuf);
    }

    printf("\nstats: rx=%" PRIu64 " tx=%" PRIu64 "\n",
           stats.rx_pkts, stats.tx_pkts);

    rte_eth_dev_stop(port_id);
    rte_eth_dev_close(port_id);
    rte_eal_cleanup();
    return 0;
}