#include "gateway_watchdog.h"

#if defined(USE_ESP32) || defined(USE_ESP8266)

#include <cmath>
#include <cstring>

#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/components/network/util.h"

#ifdef USE_ESP32
#include "esp_netif.h"
#if LWIP_IPV6
#include "lwip/netif.h"
// default_router_list[]: lwIP keeps the ND6 default routers in a private
// table with no public accessor. ESP-IDF ships the header.
#include "lwip/priv/nd6_priv.h"
#endif
#else  // USE_ESP8266
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "lwip/raw.h"
#endif

namespace esphome {
namespace gateway_watchdog {

static const char *const TAG = "gateway_watchdog";

// If loop() itself is starved for longer than this multiple of the ping
// interval, the gap is credited rather than counted against the gateway.
// An OTA write blocks the main loop for seconds at a time; without this,
// the first loop() afterwards would see a > reboot_window gap and reboot
// a perfectly healthy node.
static const uint32_t STALL_FACTOR = 4;

// A live esp_ping session emits a callback - reply or timeout - every
// ping_interval. Going this many intervals with NO callback at all means the
// session has stopped working (socket error, netif torn down and rebuilt by a
// reconnect), not that the gateway is down. Rebuild rather than reboot.
static const uint32_t CALLBACK_STALL_FACTOR = 6;

// Milliseconds from `then` to `now`, or 0 if `then` is later.
//
// The ping callbacks run on ESP-IDF's ping task and stamp last_callback_ms_ /
// last_reply_ms_ with their own millis(). That task can run between loop()
// reading millis() into `now` and using it, so a stamp can be a millisecond or
// two AHEAD of `now`. Plain unsigned subtraction turned that into 4294967295 ms:
// a healthy session logged "no ping callbacks for 4294967295 ms" and was
// rebuilt, and the same wrap on the reply stamp read as an expired reboot
// window - twice in one window, and a healthy node rebooted. The signed
// difference is still right across the 49.7-day millis() wrap for any
// interval under ~24 days, far beyond any window here.
static inline uint32_t elapsed_ms(uint32_t now, uint32_t then) {
  const int32_t d = static_cast<int32_t>(now - then);
  return d < 0 ? 0 : static_cast<uint32_t>(d);
}

#ifdef USE_ESP32
#if LWIP_IPV6
static bool netif_has_index(esp_netif_t *netif, void *ctx) {
  return (uint32_t) esp_netif_get_netif_impl_index(netif) == *static_cast<uint32_t *>(ctx);
}

// <prefix>::1 of this node's own /64 on the interface with lwIP index
// `ifindex` - on most networks, the router's address on the VLAN.
//
// Which prefix, when the node has several:
//   - preferred addresses only (esp_netif_get_all_preferred_ip6): a prefix
//     being phased out after an ISP renumber is deprecated first, and must
//     not become the new target;
//   - a ULA (fc00::/7) before a global one: it never changes when the ISP
//     renumbers, and it exists even with no upstream IPv6 at all.
// SLAAC addresses are always /64, so the prefix is the first 64 bits.
static bool prefix_router_address(uint32_t ifindex, ip_addr_t *out) {
  esp_netif_t *netif = esp_netif_find_if(netif_has_index, &ifindex);
  if (netif == nullptr)
    return false;
  esp_ip6_addr_t addrs[LWIP_IPV6_NUM_ADDRESSES];
  const int count = esp_netif_get_all_preferred_ip6(netif, addrs);
  for (const esp_ip6_addr_type_t want : {ESP_IP6_ADDR_IS_UNIQUE_LOCAL, ESP_IP6_ADDR_IS_GLOBAL}) {
    for (int i = 0; i < count; i++) {
      if (esp_netif_ip6_get_addr_type(&addrs[i]) != want)
        continue;
      ip6_addr_t router{};  // zone-less: a ULA or global address is not scoped
      router.addr[0] = addrs[i].addr[0];
      router.addr[1] = addrs[i].addr[1];
      router.addr[2] = 0;
      router.addr[3] = PP_HTONL(1);
      ip_addr_copy_from_ip6(*out, router);
      return true;
    }
  }
  return false;
}
#endif

static void ping_success_cb(esp_ping_handle_t hdl, void *args) {
  auto *ctx = static_cast<GatewayWatchdog::PingContext *>(args);
  // Checked before touching the handle: a stale session may already be deleted.
  if (!ctx->self->is_live_session(ctx->session.load()))
    return;
  uint32_t elapsed = 0;
  esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
  ctx->self->on_reply(elapsed);
}

static void ping_timeout_cb(esp_ping_handle_t hdl, void *args) {
  auto *ctx = static_cast<GatewayWatchdog::PingContext *>(args);
  if (!ctx->self->is_live_session(ctx->session.load()))
    return;
  ctx->self->on_timeout();
}
#endif  // USE_ESP32

void GatewayWatchdog::on_reply(uint32_t elapsed_ms) {
  this->last_callback_ms_ = millis();
  this->last_reply_ms_ = millis();
  this->replies_ = this->replies_ + 1;
  this->rtt_sum_ms_ = this->rtt_sum_ms_ + elapsed_ms;
  this->armed_ = true;
}

void GatewayWatchdog::on_timeout() {
  // Deliberately also stamps last_callback_ms_: a timeout proves the session
  // is alive and doing its job. Only silence means the session is gone.
  this->last_callback_ms_ = millis();
  this->timeouts_ = this->timeouts_ + 1;
}

#ifdef USE_ESP32
bool GatewayWatchdog::resolve_target_(ip_addr_t *out, uint32_t *ifindex) {
  *ifindex = 0;
  // esp_netif_get_default_netif() rather than a hardcoded "WIFI_STA_DEF"
  // key: that key does not exist on an Ethernet-only node, and asking for
  // the current default route is the right question on a node that has
  // both. Returns whichever interface actually carries the default route.
  esp_netif_t *netif = esp_netif_get_default_netif();

  if (this->target_str_ != nullptr) {
    // ipaddr_aton() parses both IPv4 and IPv6 literals.
    if (ipaddr_aton(this->target_str_, out) != 1)
      return false;
#if LWIP_IPV6
    // An IPv6 target is bound to the default interface. For a link-local
    // literal (fe80::1) that is not optional - see start_session_() - and for
    // a global one it is simply the interface the default route uses anyway.
    if (IP_IS_V6(out)) {
      if (netif == nullptr)
        return false;
      *ifindex = (uint32_t) esp_netif_get_netif_impl_index(netif);
      // prefix_router: a link-local literal stands in for "the router on
      // this VLAN"; watch its address in the node's own /64 when there is
      // one, else keep the literal.
      if (this->prefix_router_ && ip6_addr_islinklocal(ip_2_ip6(out)))
        (void) prefix_router_address(*ifindex, out);
    }
#endif
    return true;
  }

  // No explicit target: follow the default gateway, so the same config works
  // on every VLAN and re-targets if the lease or the router changes.
  if (netif == nullptr)
    return false;
#if LWIP_IPV4
  // network: enable_ipv4: false (ESPHome 2026.12+) compiles IPv4 out of lwIP.
  esp_netif_ip_info_t info;
  if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.gw.addr != 0) {
    ip_addr_set_ip4_u32_val(*out, info.gw.addr);
    return true;
  }
#endif
#if LWIP_IPV6
  // No IPv4 gateway (no DHCPv4 lease, e.g. an IPv6-only network): watch an
  // IPv6 default router learned from router advertisements. Its address is
  // the router's link-local, which is exactly the next hop the node forwards
  // through, so ICMPv6 echo to it is the same reachability test.
  //
  // lwIP keeps these in a private table with no public accessor; ESP-IDF
  // ships the header. The table belongs to the tcpip thread, hence the lock.
  //
  // Which router, when there is more than one:
  //   1. the one already being watched, if it is still advertised - so a
  //      second router appearing does not tear down a healthy session;
  //   2. else one on the default interface - a router learned on another
  //      netif (the softAP, a second NIC) is not this node's way out;
  //   3. else any live one.
  // Liveness is the RA router lifetime (invalidation_timer), not the
  // neighbour state: a router that has stopped answering is exactly the one
  // to keep pinging, so INCOMPLETE entries are not skipped the way lwIP's
  // own route selection skips them.
  const uint32_t default_index = (uint32_t) esp_netif_get_netif_impl_index(netif);
  int chosen = -1;
  {
    LwIPLock lock;
    int fallback = -1;
    for (int i = 0; i < LWIP_ND6_NUM_ROUTERS; i++) {
      const auto &router = default_router_list[i];
      if (router.neighbor_entry == nullptr || router.neighbor_entry->netif == nullptr ||
          router.invalidation_timer == 0)
        continue;
      ip_addr_t candidate;
      ip_addr_copy_from_ip6(candidate, router.neighbor_entry->next_hop_address);
      const uint32_t index = netif_get_index(router.neighbor_entry->netif);
      if (this->handle_ != nullptr && index == this->target_ifindex_ &&
          ip_addr_cmp(&candidate, &this->target_addr_)) {
        chosen = i;
        break;
      }
      if (index == default_index && chosen < 0)
        chosen = i;
      if (fallback < 0)
        fallback = i;
    }
    if (chosen < 0)
      chosen = fallback;
    if (chosen >= 0) {
      const auto &router = default_router_list[chosen];
      ip_addr_copy_from_ip6(*out, router.neighbor_entry->next_hop_address);
      *ifindex = netif_get_index(router.neighbor_entry->netif);
    }
  }

  // prefix_router: watch <prefix>::1 of the node's own /64 instead of the
  // router's link-local address - on the router's interface when there is
  // one, else the default interface. The second case is the point on a
  // network with no upstream IPv6: the router advertises its prefix with a
  // router lifetime of 0, so no default router is ever learned, yet the
  // node still has an address in the prefix to derive the target from.
  //
  // Outside the lock: esp_netif_get_all_preferred_ip6() is an esp_netif API.
  if (this->prefix_router_) {
    const uint32_t index = chosen >= 0 ? *ifindex : default_index;
    if (prefix_router_address(index, out)) {
      *ifindex = index;
      return true;
    }
    // No ULA or global address yet (still link-local only): fall back to
    // the router itself, if there is one, rather than watch nothing.
  }
  if (chosen >= 0)
    return true;
#endif
  return false;
}

bool GatewayWatchdog::open_session_(const ip_addr_t &addr, uint32_t ifindex, uint32_t session) {
  // esp_ping picks ICMP or ICMPv6 from the address type.
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.target_addr = addr;
  // Bind the session to the interface for IPv6. The default router is a
  // link-local address, and esp_ping converts the target to a sockaddr_in6
  // without its scope id, so the zone is lost. Unbound, lwIP's ip6_route()
  // then has no netif for a zone-less link-local destination from an
  // unbound source on any node with more than one netif - and ESP-IDF's
  // loopback netif means that is every node - so every sendto() fails.
  // esp_ping ignores the failure, waits out the receive timeout and reports
  // a TIMEOUT: a healthy router reads as 100% packet loss. Bound
  // (SO_BINDTODEVICE), raw_sendto() uses this netif directly and ip6_output
  // re-attaches the zone from it.
  cfg.interface = ifindex;
  cfg.count = ESP_PING_COUNT_INFINITE;
  cfg.interval_ms = this->ping_interval_;
  cfg.timeout_ms = this->ping_timeout_;

  PingContext &ctx = this->ping_contexts_[session % this->ping_contexts_.size()];
  ctx.self = this;
  ctx.session.store(session);

  esp_ping_callbacks_t cbs;
  memset(&cbs, 0, sizeof(cbs));
  cbs.cb_args = &ctx;
  cbs.on_ping_success = ping_success_cb;
  cbs.on_ping_timeout = ping_timeout_cb;

  if (esp_ping_new_session(&cfg, &cbs, &this->handle_) != ESP_OK) {
    this->handle_ = nullptr;
    ESP_LOGW(TAG, "esp_ping_new_session failed");
    return false;
  }
  // Published before start: the first callback can arrive as soon as it runs.
  this->live_session_.store(session);
  if (esp_ping_start(this->handle_) != ESP_OK) {
    this->live_session_.store(0);
    esp_ping_delete_session(this->handle_);
    this->handle_ = nullptr;
    ESP_LOGW(TAG, "esp_ping_start failed");
    return false;
  }
  return true;
}

void GatewayWatchdog::close_session_() {
  if (this->handle_ != nullptr) {
    esp_ping_stop(this->handle_);
    esp_ping_delete_session(this->handle_);
    this->handle_ = nullptr;
  }
}

bool GatewayWatchdog::session_open_() const { return this->handle_ != nullptr; }

// esp_ping runs its own task; there is nothing to drive from loop().
void GatewayWatchdog::ping_tick_(uint32_t now) {}

#else  // USE_ESP8266

// IPv4 only: the ESP8266 build has no IPv6 router discovery to fall back on,
// and __init__.py rejects IPv6 targets and prefix_router there.
bool GatewayWatchdog::resolve_target_(ip_addr_t *out, uint32_t *ifindex) {
  *ifindex = 0;
  if (this->target_str_ != nullptr)
    return ipaddr_aton(this->target_str_, out) == 1;
  // netif_default is the station interface whenever the node is connected,
  // which loop() has checked before getting here.
  if (netif_default == nullptr)
    return false;
  const ip4_addr_t *gw = netif_ip4_gw(netif_default);
  if (gw == nullptr || ip4_addr_isany(gw))
    return false;
  ip_addr_copy_from_ip4(*out, *gw);
  return true;
}

// Bytes of payload after the 8-byte echo header, as esp_ping sends.
static const uint16_t ECHO_PAYLOAD = 32;

// lwIP hands a raw IPv4 socket every ICMP packet, IP header included, before
// its own ICMP code sees it. Keep only replies to this session's echo
// requests (return 1: consumed) and pass everything else on (return 0) -
// eating an echo REQUEST here would stop the node answering pings itself.
uint8_t gateway_watchdog_raw_recv(void *arg, raw_pcb *pcb, pbuf *p, const ip_addr_t *addr) {
  auto *self = static_cast<GatewayWatchdog *>(arg);
  if (p->tot_len < IP_HLEN)
    return 0;
  const auto *iph = static_cast<const ip_hdr *>(p->payload);
  struct icmp_echo_hdr echo;
  if (pbuf_copy_partial(p, &echo, sizeof(echo), IPH_HL_BYTES(iph)) != sizeof(echo))
    return 0;
  if (ICMPH_TYPE(&echo) != ICMP_ER || lwip_ntohs(echo.id) != self->echo_id_ ||
      !ip_addr_cmp(addr, &self->target_addr_))
    return 0;
  // Ours. A late reply to an earlier request is dropped; it is not this one.
  if (self->echo_outstanding_ && lwip_ntohs(echo.seqno) == self->echo_seq_) {
    self->echo_outstanding_ = false;
    self->on_reply(millis() - self->echo_sent_ms_);
  }
  pbuf_free(p);
  return 1;
}

bool GatewayWatchdog::open_session_(const ip_addr_t &addr, uint32_t ifindex, uint32_t session) {
  this->pcb_ = raw_new(IP_PROTO_ICMP);
  if (this->pcb_ == nullptr) {
    ESP_LOGW(TAG, "raw_new failed");
    return false;
  }
  raw_recv(this->pcb_, gateway_watchdog_raw_recv, this);
  // The session number is the echo identifier: different for every session,
  // which is how a reply to a closed one is told apart.
  this->echo_id_ = static_cast<uint16_t>(session);
  this->echo_seq_ = 0;
  this->echo_outstanding_ = false;
  this->sent_once_ = false;
  // There is no other thread here, so the session is live at once.
  this->live_session_.store(session);
  return true;
}

void GatewayWatchdog::close_session_() {
  if (this->pcb_ != nullptr) {
    raw_remove(this->pcb_);
    this->pcb_ = nullptr;
  }
  this->echo_outstanding_ = false;
}

bool GatewayWatchdog::session_open_() const { return this->pcb_ != nullptr; }

// What esp_ping's task does on the ESP32: one echo request per ping
// interval, and a timeout for any not answered within ping_timeout.
void GatewayWatchdog::ping_tick_(uint32_t now) {
  if (this->pcb_ == nullptr)
    return;
  if (this->echo_outstanding_ && elapsed_ms(now, this->echo_sent_ms_) >= this->ping_timeout_) {
    this->echo_outstanding_ = false;
    this->on_timeout();
  }
  if (this->echo_outstanding_ || (this->sent_once_ && elapsed_ms(now, this->last_send_ms_) < this->ping_interval_))
    return;

  this->sent_once_ = true;
  this->last_send_ms_ = now;
  const uint16_t len = sizeof(struct icmp_echo_hdr) + ECHO_PAYLOAD;
  pbuf *p = pbuf_alloc(PBUF_IP, len, PBUF_RAM);
  if (p == nullptr) {
    // Out of memory is not the gateway's fault, but it is not a reply either.
    this->on_timeout();
    return;
  }
  auto *echo = static_cast<struct icmp_echo_hdr *>(p->payload);
  ICMPH_TYPE_SET(echo, ICMP_ECHO);
  ICMPH_CODE_SET(echo, 0);
  echo->id = lwip_htons(this->echo_id_);
  echo->seqno = lwip_htons(++this->echo_seq_);
  auto *data = reinterpret_cast<uint8_t *>(echo) + sizeof(struct icmp_echo_hdr);
  for (uint16_t i = 0; i < ECHO_PAYLOAD; i++)
    data[i] = static_cast<uint8_t>(i);
  echo->chksum = 0;
  echo->chksum = inet_chksum(echo, len);
  const err_t err = raw_sendto(this->pcb_, p, &this->target_addr_);
  pbuf_free(p);
  if (err != ERR_OK) {
    // As esp_ping reports a request it could not send: a timeout.
    this->on_timeout();
    return;
  }
  this->echo_sent_ms_ = now;
  this->echo_outstanding_ = true;
}

#endif  // USE_ESP8266

void GatewayWatchdog::stop_session_() {
  // Withdraw it first, so nothing delivered from here on counts.
  this->live_session_.store(0);
  this->close_session_();
  this->armed_ = false;
}

bool GatewayWatchdog::start_session_(const ip_addr_t &addr, uint32_t ifindex) {
  this->stop_session_();

  // Never 0, which means "no session".
  if (++this->next_session_ == 0)
    this->next_session_ = 1;
  // The target is set before the session opens: on the ESP8266 the receive
  // callback compares against it.
  this->target_addr_ = addr;
  this->target_ifindex_ = ifindex;
  if (!this->open_session_(addr, ifindex, this->next_session_))
    return false;

  this->last_reply_ms_ = millis();
  this->last_callback_ms_ = millis();
  this->session_rebuilt_for_window_ = false;
  // ipaddr_ntoa_r, not ipaddr_ntoa: the latter returns a shared static
  // buffer that any other task formatting an address can overwrite.
  char addr_str[IPADDR_STRLEN_MAX];
  ipaddr_ntoa_r(&addr, addr_str, sizeof(addr_str));
  if (ifindex != 0) {
    ESP_LOGI(TAG, "watching %s on netif %" PRIu32, addr_str, ifindex);
  } else {
    ESP_LOGI(TAG, "watching %s", addr_str);
  }
  return true;
}

void GatewayWatchdog::setup() {
  this->last_loop_ms_ = millis();

  // Restore the reboot budget. It has to outlive a reboot to mean anything.
  this->pref_ = global_preferences->make_preference<uint32_t>(fnv1_hash("gateway_watchdog_reboots"));
  uint32_t stored = 0;
  if (this->pref_.load(&stored))
    this->reboots_used_ = stored;
  if (this->reboots_used_ > 0) {
    ESP_LOGW(TAG, "restored reboot budget: %" PRIu32 " of %" PRIu32 " used",
             this->reboots_used_, this->max_reboots_);
  }
}

void GatewayWatchdog::save_budget_() {
  this->pref_.save(&this->reboots_used_);
  global_preferences->sync();
}

void GatewayWatchdog::loop() {
  const uint32_t now = millis();
  const uint32_t stall_limit = this->ping_interval_ * STALL_FACTOR;

  // Nothing at all until the node has settled. A freshly booted node is
  // still bringing up WiFi, DHCP and mDNS; starting a ping session into
  // that churn invites a broken socket, and treating the churn as an
  // outage would reboot a node that is merely still starting.
  //
  // Keep the stall clock running while we wait. setup() stamps last_loop_ms_,
  // and returning here without refreshing it meant the first armed loop() saw
  // the whole arm delay as a gap: every node logged "loop starved ~59700 ms"
  // on every boot (arm_delay minus setup time). Waiting on purpose is not a
  // stall, and a false warning there hides the real one an OTA can cause.
  if (!this->past_arm_delay_) {
    if (now < this->arm_delay_) {
      this->last_loop_ms_ = now;
      return;
    }
    this->past_arm_delay_ = true;
    // The health clock starts when watching does.
    this->last_trouble_ms_ = now;
  }

  // Reward a long healthy run by returning the budget. Without this the
  // cap is one-way and a node that misbehaved once months ago would never
  // be allowed to protect itself again.
  //
  // "Healthy" = no reboot window has expired for budget_reset_after_, and
  // the gateway is currently reachable. Not merely uptime: a gateway that
  // keeps flapping re-arms between outages, and an uptime test returned the
  // budget every hour to exactly the node that was spending it.
  if (!this->budget_reset_done_ && this->reboots_used_ > 0 && this->armed_ &&
      (now - this->last_trouble_ms_) > this->budget_reset_after_) {
    ESP_LOGW(TAG, "healthy for %" PRIu32 " ms - resetting reboot budget",
             this->budget_reset_after_);
    this->reboots_used_ = 0;
    this->budget_reset_done_ = true;
    this->save_budget_();
#ifdef USE_SENSOR
    if (this->reboots_used_sensor_ != nullptr)
      this->reboots_used_sensor_->publish_state(0);
#endif
  }

  if (this->last_loop_ms_ != 0 && (now - this->last_loop_ms_) > stall_limit) {
    ESP_LOGW(TAG, "loop starved %" PRIu32 " ms - crediting window",
             now - this->last_loop_ms_);
    this->last_reply_ms_ = now;
  }
  this->last_loop_ms_ = now;

  // A down link is the network component's own problem (and, on WiFi,
  // wifi.reboot_timeout's). Overlapping them would only make the reboot
  // reason ambiguous. network::is_connected() covers WiFi and Ethernet.
  if (!network::is_connected()) {
    this->last_reply_ms_ = now;
    return;
  }

  ip_addr_t addr;
  uint32_t ifindex;
  if (!this->resolve_target_(&addr, &ifindex)) {
    this->last_reply_ms_ = now;
    return;
  }

  if (!this->session_open_() || ifindex != this->target_ifindex_ ||
      !ip_addr_cmp(&addr, &this->target_addr_)) {
    this->start_session_(addr, ifindex);
    return;
  }
  this->ping_tick_(now);

  // The session should be emitting a callback every ping_interval, reply or
  // timeout. Total silence means the session died rather than the gateway.
  // Rebuild it; start_session_ clears armed_, so the node must reach the
  // gateway again before a reboot is even on the table.
  const uint32_t silence = elapsed_ms(now, this->last_callback_ms_);
  if (silence > this->ping_interval_ * CALLBACK_STALL_FACTOR) {
    ESP_LOGW(TAG, "no ping callbacks for %" PRIu32 " ms - rebuilding session", silence);
    this->start_session_(addr, ifindex);
    return;
  }

  // Never reboot on a target we have not reached even once. A node that
  // has never seen its gateway (wrong VLAN, config sent to the wrong
  // device) must not sit in a reboot loop.
  if (!this->armed_)
    return;

  // End the outage the last rebuild was spent on. start_session_ clears the
  // flag, but the caller sets it straight back, so without this it stayed set
  // after a recovery and a separate outage days later rebooted after a single
  // window - no rebuild at all, contrary to the comment further down.
  //
  // "Recovered" = the gateway answered for longer than a reboot window after
  // the rebuild. Not just "armed again": re-arming on the new session is the
  // precondition for the reboot below, so clearing on it would mean never
  // rebooting. The loop-stall and link-down credits also move last_reply_ms_,
  // which can only err towards another rebuild instead of a reboot.
  if (this->session_rebuilt_for_window_ &&
      elapsed_ms(this->last_reply_ms_, this->rebuilt_at_ms_) > this->reboot_window_)
    this->session_rebuilt_for_window_ = false;

  const uint32_t since = elapsed_ms(now, this->last_reply_ms_);
  if (since <= this->reboot_window_)
    return;

  // From here on the reboot window has expired: whatever happens next, this
  // was not a healthy stretch.
  this->last_trouble_ms_ = now;

  if (!this->reboot_enabled_) {
    ESP_LOGE(TAG, "gateway unreachable %" PRIu32 " ms (reboot disabled)", since);
    this->last_reply_ms_ = now;
    return;
  }

  // A window expired with a session that looked alive. Before power-cycling
  // whatever this node drives, spend one more window on a freshly built
  // session: if the old one was subtly broken, the rebuild fixes it and the
  // node re-arms instead of rebooting. Only a second full window - on a
  // session we just created, having reached the gateway since - reboots.
  if (!this->session_rebuilt_for_window_) {
    ESP_LOGW(TAG, "gateway unreachable %" PRIu32 " ms - rebuilding session before "
                  "considering a reboot", since);
    this->start_session_(addr, ifindex);
    this->session_rebuilt_for_window_ = true;
    this->rebuilt_at_ms_ = now;
    return;
  }

  // The budget. Everything above tries to avoid a needless reboot; this is
  // the backstop that holds even if all of it is wrong about the cause. Two
  // reboots is recovery; the third is a node stuck in a loop, and a node
  // sitting up and reporting 100% loss is far more useful than one power
  // cycling every few minutes.
  // max_reboots: 0 means UNLIMITED - keep rebooting for as long as the
  // gateway stays unreachable. Use it when a node is more useful cycling
  // than sitting unreachable, and accept that a mistaken diagnosis then
  // costs an unbounded reboot loop. Any value above 0 caps it.
  if (this->max_reboots_ > 0 && this->reboots_used_ >= this->max_reboots_) {
    ESP_LOGE(TAG, "gateway unreachable %" PRIu32 " ms but reboot budget spent "
                  "(%" PRIu32 "/%" PRIu32 ") - staying up and reporting",
             since, this->reboots_used_, this->max_reboots_);
    this->last_reply_ms_ = now;  // don't spin on this branch every loop
    return;
  }

  this->reboots_used_ = this->reboots_used_ + 1;
  this->save_budget_();
  ESP_LOGE(TAG, "gateway unreachable %" PRIu32 " ms after session rebuild - rebooting "
                "(%" PRIu32 "/%" PRIu32 " of budget)",
           since, this->reboots_used_, this->max_reboots_);
  App.safe_reboot();
}

void GatewayWatchdog::update() {
  const uint32_t replies = this->replies_;
  const uint32_t timeouts = this->timeouts_;
  const uint32_t rtt_sum = this->rtt_sum_ms_;
  this->replies_ = 0;
  this->timeouts_ = 0;
  this->rtt_sum_ms_ = 0;

#ifdef USE_SENSOR
  const uint32_t total = replies + timeouts;
  if (this->packet_loss_sensor_ != nullptr) {
    // No echo requests completed in this window at all (session not up
    // yet, or WiFi down) - publishing 0% would read as "healthy".
    if (total == 0) {
      this->packet_loss_sensor_->publish_state(NAN);
    } else {
      this->packet_loss_sensor_->publish_state(100.0f * (float) timeouts / (float) total);
    }
  }
  if (this->reboots_used_sensor_ != nullptr)
    this->reboots_used_sensor_->publish_state((float) this->reboots_used_);
  if (this->round_trip_time_sensor_ != nullptr) {
    if (replies == 0) {
      this->round_trip_time_sensor_->publish_state(NAN);
    } else {
      this->round_trip_time_sensor_->publish_state((float) rtt_sum / (float) replies);
    }
  }
#else
  // No sensors configured: the counters are still drained each period so
  // they cannot grow without bound, and there is nothing to publish.
  (void) replies;
  (void) timeouts;
  (void) rtt_sum;
#endif
}

void GatewayWatchdog::dump_config() {
  ESP_LOGCONFIG(TAG, "Gateway Watchdog:");
  if (this->target_str_ != nullptr) {
    ESP_LOGCONFIG(TAG, "  Target: %s (static)", this->target_str_);
  } else {
    ESP_LOGCONFIG(TAG, "  Target: default gateway (DHCPv4, else IPv6 default router)");
  }
  if (this->prefix_router_) {
    ESP_LOGCONFIG(TAG, "  Prefix router: link-local routers replaced by <prefix>::1 of this node's /64");
  }
  ESP_LOGCONFIG(TAG, "  Ping interval: %" PRIu32 " ms", this->ping_interval_);
  ESP_LOGCONFIG(TAG, "  Ping timeout: %" PRIu32 " ms", this->ping_timeout_);
  ESP_LOGCONFIG(TAG, "  Reboot window: %" PRIu32 " ms", this->reboot_window_);
  ESP_LOGCONFIG(TAG, "  Reboot enabled: %s", YESNO(this->reboot_enabled_));
  if (this->max_reboots_ == 0) {
    ESP_LOGCONFIG(TAG, "  Reboot budget: UNLIMITED (%" PRIu32 " used so far)", this->reboots_used_);
  } else {
    ESP_LOGCONFIG(TAG, "  Reboot budget: %" PRIu32 " used of %" PRIu32,
                  this->reboots_used_, this->max_reboots_);
  }
  ESP_LOGCONFIG(TAG, "  Budget resets after: %" PRIu32 " ms healthy", this->budget_reset_after_);
  ESP_LOGCONFIG(TAG, "  Arm delay: %" PRIu32 " ms", this->arm_delay_);
}

}  // namespace gateway_watchdog
}  // namespace esphome

#endif  // USE_ESP32 || USE_ESP8266
