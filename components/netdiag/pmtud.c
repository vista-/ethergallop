// #include <string.h>
// #include <errno.h>
// #include <inttypes.h>
// #include <fcntl.h>
// #include <unistd.h>
// #include <sys/ioctl.h>
// #include <sys/select.h>
// #include <sys/socket.h>
// #include <netinet/in.h>
// #include <arpa/inet.h>
// #include "esp_log.h"
// #include "esp_random.h"
// #include "esp_netif.h"
// #include "esp_netif_net_stack.h"
// #include "lwip/prot/ethernet.h"
// #include "lwip/etharp.h"
// #include "esp_vfs_l2tap.h"
// #include "icmp_proto.h"
// #include "pmtud.h"

// static const char *TAG = "netdiag/pmtud";

// // Same target ping.c already uses elsewhere in this component --
// // reusing it means no new external dependency for this test.
// #define PMTUD_TARGET_HOST "1.1.1.1"

// #define PMTUD_MIN_MTU        68   // RFC 791's guaranteed minimum -- every IPv4 path must support this
// #define PMTUD_MAX_MTU        1500 // standard Ethernet; jumbo frames aren't covered by this search
// #define PMTUD_ASSUMED_IP_HDR 20   // no-options IPv4 header
// #define PMTUD_PROBE_TIMEOUT_MS 500
// #define PMTUD_BINARY_SEARCH_ITERATIONS 8
// #define PMTUD_TTL 64
// #define PMTUD_ARP_WAIT_MS 1000

// typedef enum {
//     PMTUD_PROBE_OK,         // Echo Reply received -- this size got through
//     PMTUD_PROBE_TOO_BIG,    // Fragmentation Needed received (next_hop_mtu in *out_next_hop_mtu, 0 if not reported)
//     PMTUD_PROBE_NO_RESPONSE // timeout -- could be "too big and silently dropped" or "target unreachable"
// } pmtud_probe_result_t;

// // Internet checksum (RFC 1071). Deliberately NOT byte-swapped when
// // written back into the checksum field -- see the note in rfc2544's
// // equivalent, same reasoning applies here.
// static uint16_t inet_checksum(const void *data, size_t len)
// {
//     const uint16_t *buf = data;
//     uint32_t sum = 0;
//     for (; len > 1; len -= 2) sum += *buf++;
//     if (len == 1) sum += *(const uint8_t *)buf;
//     while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
//     return (uint16_t)~sum;
// }

// // PMTUD's target is off-subnet, so the frame we send needs the
// // *gateway's* MAC as its Ethernet destination, not the target's --
// // unlike rfc2544_engine's loopback tests, which stay on-link and can
// // just broadcast. Tries the ARP cache first; if it's cold, forces
// // resolution the lazy way (a throwaway UDP socket send makes lwIP's
// // normal IP output path ARP-resolve the gateway for us) and retries.
// //
// // FILL IN: replace this with however `connect` already exposes the
// // active esp_netif_t* -- e.g. connect_get_netif() -- if it has one.
// // Falling back to esp_netif_get_default_netif() here as a stand-in.
// static bool resolve_gateway_mac(esp_netif_t *netif, uint32_t dst_ip, uint8_t out_mac[6])
// {
//     esp_netif_ip_info_t ip_info;
//     if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) return false;

//     // If the target is on-link, ARP for it directly; otherwise ARP
//     // for the gateway -- that's whose MAC actually goes in the frame.
//     bool on_link = (dst_ip & ip_info.netmask.addr) == (ip_info.ip.addr & ip_info.netmask.addr);
//     ip4_addr_t next_hop;
//     next_hop.addr = on_link ? dst_ip : ip_info.gw.addr;

//     struct netif *lwip_netif = esp_netif_get_netif_impl(netif);
//     if (!lwip_netif) return false;

//     struct eth_addr *eth_ret;
//     const ip4_addr_t *ip_ret;

//     if (etharp_find_addr(lwip_netif, &next_hop, &eth_ret, &ip_ret) >= 0) {
//         memcpy(out_mac, eth_ret->addr, 6);
//         return true;
//     }

//     // Cold ARP cache -- force resolution via a dummy UDP send, which
//     // routes through lwIP's normal ip_output() and triggers the ARP
//     // request as a side effect. Discard the result; we only care
//     // about the cache getting populated.
//     int probe_sock = socket(AF_INET, SOCK_DGRAM, 0);
//     if (probe_sock >= 0) {
//         struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = dst_ip };
//         sendto(probe_sock, "", 1, 0, (struct sockaddr *)&dst, sizeof(dst));
//         close(probe_sock);
//     }

//     int64_t deadline = esp_timer_get_time() + (int64_t)PMTUD_ARP_WAIT_MS * 1000;
//     while (esp_timer_get_time() < deadline) {
//         if (etharp_find_addr(lwip_netif, &next_hop, &eth_ret, &ip_ret) >= 0) {
//             memcpy(out_mac, eth_ret->addr, 6);
//             return true;
//         }
//         vTaskDelay(pdMS_TO_TICKS(50));
//     }
//     return false;
// }

// // Builds a full Ethernet+IP+ICMP frame with DF set in the IP header
// // and hands it directly to the L2TAP fd, same as rfc2544_engine's
// // raw-frame path -- lwIP's socket layer has no way to set DF itself,
// // so this bypasses it entirely rather than trying IP_HDRINCL (which
// // lwIP's BSD socket shim doesn't implement either).
// //
// // FILL IN: field names in ipv4_hdr_t below -- match to net_headers.h.
// static bool send_probe(int fd_tx, const uint8_t our_mac[6], const uint8_t gw_mac[6],
//                         uint32_t src_ip, uint32_t dst_ip,
//                         uint16_t ip_total_len, uint16_t id, uint16_t seq)
// {
//     uint16_t icmp_len = ip_total_len - PMTUD_ASSUMED_IP_HDR;
//     size_t wire_len = sizeof(struct eth_hdr) + ip_total_len;
//     if (wire_len < 60) wire_len = 60;

//     uint8_t *frame = calloc(1, wire_len);
//     if (!frame) return false;

//     struct eth_hdr *eh = (struct eth_hdr *)frame;
//     memcpy(eh->dest.addr, gw_mac, 6);
//     memcpy(eh->src.addr, our_mac, 6);
//     eh->type = htons(ETHTYPE_IP);

//     ipv4_hdr_t *iph = (ipv4_hdr_t *)(frame + sizeof(struct eth_hdr));
//     iph->ver_ihl = (4 << 4) | 5;
//     iph->tos         = 0;
//     iph->total_len   = htons(ip_total_len);
//     iph->id          = htons(id);
//     iph->flags_frag  = htons(0x4000); // DF set, no fragment offset
//     iph->ttl         = PMTUD_TTL;
//     iph->protocol    = IPPROTO_ICMP;
//     iph->checksum    = 0;
//     iph->src_addr    = src_ip;
//     iph->dst_addr    = dst_ip;
//     iph->checksum    = inet_checksum(iph, PMTUD_ASSUMED_IP_HDR);

//     icmp_echo_hdr_t *icmp = (icmp_echo_hdr_t *)((uint8_t *)iph + PMTUD_ASSUMED_IP_HDR);
//     icmp->type     = ICMP_TYPE_ECHO_REQUEST;
//     icmp->code     = 0;
//     icmp->checksum = 0;
//     icmp->id       = id;
//     icmp->seq      = seq;
//     icmp->checksum = inet_checksum(icmp, icmp_len);

//     bool ok = write(fd_tx, frame, wire_len) >= 0;
//     if (!ok) ESP_LOGW(TAG, "raw send failed: %s", strerror(errno));
//     free(frame);
//     return ok;
// }

// // Blocking, single-shot receive with timeout -- PMTUD runs on-demand
// // rather than keeping a persistent RX task like rfc2544_engine does,
// // since only one probe is ever outstanding at a time.
// static pmtud_probe_result_t recv_probe_result(int fd_rx, uint16_t id, uint16_t seq,
//                                                int64_t deadline_us, uint16_t *out_next_hop_mtu)
// {
//     uint8_t buf[1600];
//     while (true) {
//         int64_t remaining_us = deadline_us - esp_timer_get_time();
//         if (remaining_us <= 0) return PMTUD_PROBE_NO_RESPONSE;

//         fd_set rfds;
//         FD_ZERO(&rfds);
//         FD_SET(fd_rx, &rfds);
//         struct timeval tv = { .tv_sec = remaining_us / 1000000, .tv_usec = remaining_us % 1000000 };
//         int sel = select(fd_rx + 1, &rfds, NULL, NULL, &tv);
//         if (sel <= 0) return PMTUD_PROBE_NO_RESPONSE;

//         int n = read(fd_rx, buf, sizeof(buf));
//         if (n < (int)(sizeof(struct eth_hdr) + PMTUD_ASSUMED_IP_HDR + 1)) continue;

//         const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(buf + sizeof(struct eth_hdr));
//         int ip_hdr_len = ipv4_hdr_len(ip);
//         int ip_total = n - (int)sizeof(struct eth_hdr);
//         if (ip_total < ip_hdr_len + 1) continue;

//         const uint8_t *icmp = (const uint8_t *)ip + ip_hdr_len;
//         int icmp_len = ip_total - ip_hdr_len;

//         if (icmp[0] == ICMP_TYPE_ECHO_REPLY && icmp_len >= (int)sizeof(icmp_echo_hdr_t)) {
//             const icmp_echo_hdr_t *reply = (const icmp_echo_hdr_t *)icmp;
//             if (reply->id == id && reply->seq == seq) return PMTUD_PROBE_OK;
//             continue;
//         }

//         if (icmp[0] == ICMP_TYPE_DEST_UNREACH && icmp[1] == ICMP_CODE_FRAG_NEEDED &&
//             icmp_len >= (int)sizeof(icmp_frag_needed_hdr_t)) {
//             const icmp_frag_needed_hdr_t *frag = (const icmp_frag_needed_hdr_t *)icmp;
//             *out_next_hop_mtu = ntohs(frag->next_hop_mtu);
//             return PMTUD_PROBE_TOO_BIG;
//         }
//         // anything else -- keep waiting until the deadline
//     }
// }

// static pmtud_probe_result_t probe_size(int fd_tx, int fd_rx, const uint8_t our_mac[6], const uint8_t gw_mac[6],
//                                         uint32_t src_ip, uint32_t dst_ip,
//                                         uint16_t size, uint16_t id, uint16_t *seq,
//                                         uint16_t *out_next_hop_mtu)
// {
//     (*seq)++;
//     if (!send_probe(fd_tx, our_mac, gw_mac, src_ip, dst_ip, size, id, *seq)) {
//         return PMTUD_PROBE_NO_RESPONSE;
//     }
//     int64_t deadline = esp_timer_get_time() + (int64_t)PMTUD_PROBE_TIMEOUT_MS * 1000;
//     return recv_probe_result(fd_rx, id, *seq, deadline, out_next_hop_mtu);
// }

// void pmtud_discover(netdiag_pmtud_result_t *out)
// {
//     netdiag_pmtud_result_t result = { .ran = true };

//     // FILL IN: swap for however `connect` exposes the active
//     // esp_netif_t* (e.g. connect_get_netif()) instead of this.
//     esp_netif_t *netif = esp_netif_get_default_netif();
//     if (!netif) {
//         result.error = ENODEV;
//         if (out) *out = result;
//         return;
//     }

//     struct sockaddr_in dest = { .sin_family = AF_INET };
//     inet_pton(AF_INET, PMTUD_TARGET_HOST, &dest.sin_addr);
//     uint32_t dst_ip = dest.sin_addr.s_addr;

//     esp_netif_ip_info_t ip_info;
//     if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) {
//         result.error = ENODEV;
//         if (out) *out = result;
//         return;
//     }
//     uint32_t src_ip = ip_info.ip.addr;

//     uint8_t our_mac[6], gw_mac[6];
//     if (esp_netif_get_mac(netif, our_mac) != ESP_OK) {
//         result.error = ENODEV;
//         if (out) *out = result;
//         return;
//     }
//     if (!resolve_gateway_mac(netif, dst_ip, gw_mac)) {
//         ESP_LOGW(TAG, "PMTUD: couldn't resolve gateway MAC via ARP");
//         result.error = EHOSTUNREACH;
//         if (out) *out = result;
//         return;
//     }

//     int fd_rx = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
//     if (fd_rx < 0) {
//         ESP_LOGE(TAG, "L2TAP open (RX) failed: %s", strerror(errno));
//         result.error = errno;
//         if (out) *out = result;
//         return;
//     }
//     ioctl(fd_rx, L2TAP_S_INTF_DEVICE, "ETH_DEF");
//     uint16_t ethertype_filter = ETHTYPE_IP;
//     ioctl(fd_rx, L2TAP_S_RCV_FILTER, &ethertype_filter);

//     int fd_tx = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
//     if (fd_tx < 0) {
//         ESP_LOGE(TAG, "L2TAP open (TX) failed: %s", strerror(errno));
//         result.error = errno;
//         close(fd_rx);
//         if (out) *out = result;
//         return;
//     }
//     ioctl(fd_tx, L2TAP_S_INTF_DEVICE, "ETH_DEF");

//     uint16_t id = (uint16_t)esp_random();
//     uint16_t seq = 0;
//     uint16_t next_hop_mtu = 0;

//     // Floor probe: if even the universally-guaranteed minimum gets
//     // no response, fail now rather than searching further.
//     if (probe_size(fd_tx, fd_rx, our_mac, gw_mac, src_ip, dst_ip,
//                     PMTUD_MIN_MTU, id, &seq, &next_hop_mtu) != PMTUD_PROBE_OK) {
//         ESP_LOGW(TAG, "PMTUD: no response at all to %s, even at the %d-byte floor -- "
//                       "unreachable or ICMP blocked on the path", PMTUD_TARGET_HOST, PMTUD_MIN_MTU);
//         result.error = ETIMEDOUT;
//         close(fd_tx);
//         close(fd_rx);
//         if (out) *out = result;
//         return;
//     }

//     uint32_t lo = PMTUD_MIN_MTU, hi = PMTUD_MAX_MTU;
//     pmtud_probe_result_t top = probe_size(fd_tx, fd_rx, our_mac, gw_mac, src_ip, dst_ip,
//                                            PMTUD_MAX_MTU, id, &seq, &next_hop_mtu);

//     if (top == PMTUD_PROBE_OK) {
//         lo = PMTUD_MAX_MTU;
//     } else if (top == PMTUD_PROBE_TOO_BIG && next_hop_mtu >= PMTUD_MIN_MTU && next_hop_mtu <= PMTUD_MAX_MTU) {
//         lo = next_hop_mtu;
//         ESP_LOGI(TAG, "PMTUD: router reported next-hop MTU directly: %" PRIu32, lo);
//     } else {
//         hi = PMTUD_MAX_MTU - 1;
//         for (int i = 0; i < PMTUD_BINARY_SEARCH_ITERATIONS && lo < hi; i++) {
//             uint32_t mid = (lo + hi + 1) / 2;
//             pmtud_probe_result_t r = probe_size(fd_tx, fd_rx, our_mac, gw_mac, src_ip, dst_ip,
//                                                  mid, id, &seq, &next_hop_mtu);
//             if (r == PMTUD_PROBE_OK) lo = mid; else hi = mid - 1;
//         }
//     }

//     close(fd_tx);
//     close(fd_rx);

//     result.ok = true;
//     result.pmtu = (uint16_t)lo;
//     ESP_LOGI(TAG, "PMTUD to %s: %u bytes", PMTUD_TARGET_HOST, result.pmtu);

//     if (out) *out = result;
// }