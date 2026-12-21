/*
 * Matter device implementation for Shelly 1 Gen4 (ESP32-C6).
 *
 * Endpoints are created dynamically based on script slot configuration.
 * Each script slot with a non-NONE type gets a corresponding Matter endpoint.
 * Supported endpoint types:
 *   ONOFF_TOGGLE  → OnOff Light Switch + LevelControl + ColorControl + Binding
 *   ONOFF_STATE   → OnOff Light Switch + Binding (state-follow)
 *   TEMPERATURE   → Temperature Sensor (server)
 *   ILLUMINANCE   → Illuminance Sensor (server, lux set from Lua)
 *   OCCUPANCY     → Occupancy Sensor (server)
 *   CONTACT       → Contact Sensor / BooleanState (server, set from Lua)
 *   RELAY         → OnOff Light (server, physical relay)
 *
 * Command emit to bound nodes/groups:
 *   - Scripts call endpoint.command("toggle") etc.
 *   - Data is scheduled to the CHIP thread
 *   - SwitchWorkerFunction iterates the BindingTable and sends commands
 *     directly via FindOrEstablishSession + InvokeCommandRequest.
 */

#include "matter_device.h"

extern "C" {
#include "app_config.h"
#include "hw_config.h"
#include "relay.h"
#include "strip_meter.h"
#include "ota.h"
#include "settings.h"
#include "wifi_coex.h"
#include "shelly_boot.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "nvs.h"
}

#include <cinttypes>
#include <psa/crypto.h>
#include <cmath>

#include <esp_matter.h>
#include <esp_matter_attribute_utils.h>
#include <esp_matter_endpoint.h>
#include <esp_matter_cluster.h>
#include <esp_matter_core.h>
#include <esp_matter_ota.h>

#include <app/server/Server.h>
#include <app/clusters/bindings/binding-table.h>
#include <app/clusters/switch-server/CodegenIntegration.h>
#include <app/clusters/electrical-power-measurement-server/ElectricalPowerMeasurementCluster.h>
#include <app/reporting/reporting.h>
#include <app/OperationalSessionSetup.h>
#include <app-common/zap-generated/cluster-objects.h>
#include <app-common/zap-generated/attributes/Accessors.h>
#include <controller/InvokeInteraction.h>
#include <controller/ReadInteraction.h>
#include <credentials/FabricTable.h>
#include <credentials/GroupDataProvider.h>
#include <transport/SessionHolder.h>
#include <platform/PlatformManager.h>
#include <platform/ThreadStackManager.h>
#include <platform/ConnectivityManager.h>
#if CONFIG_ENABLE_CHIPOBLE
#include <platform/internal/BLEManager.h>
#endif
#include <lib/dnssd/platform/Dnssd.h>

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
#include <platform/ESP32/OpenthreadLauncher.h>
#include "esp_openthread_types.h"
#include "esp_openthread.h"
#include "esp_timer.h"
#include <openthread/instance.h>
#include <openthread/thread.h>
#include <openthread/ip6.h>
#include <openthread/link.h>
#include <openthread/netdata.h>
#if CONFIG_OPENTHREAD_SRP_CLIENT
#include <openthread/srp_client.h>
#endif
#if CONFIG_OPENTHREAD_DNS_CLIENT
#include <openthread/dns_client.h>
#endif
#include <openthread/thread_ftd.h>
#include "openthread_custom_config.h"
#if OPENTHREAD_CONFIG_SRP_SERVER_ENABLE
#include <openthread/srp_server.h>
#endif

/* Default config macros are NOT provided by esp_openthread.h in esp-matter/
 * esp-idf — canonical Shelly Thread firmware defines them locally. Same
 * values here: native 802.15.4 radio (ESP32-C6), no host bridge,
 * NVS partition for SRP key storage. */
#define ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG()                                           \
    {                                                                                   \
        .radio_mode = RADIO_MODE_NATIVE,                                                \
    }
#define ESP_OPENTHREAD_DEFAULT_HOST_CONFIG()                                            \
    {                                                                                   \
        .host_connection_mode = HOST_CONNECTION_MODE_NONE,                              \
    }
#define ESP_OPENTHREAD_DEFAULT_PORT_CONFIG()                                            \
    {                                                                                   \
        .storage_partition_name = "nvs", .netif_queue_size = 10, .task_queue_size = 10, \
    }
#endif

static const char *TAG = "matter_dev";

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::cluster;
using namespace esp_matter::endpoint;
using namespace chip;
using namespace chip::app::Clusters;

/* The Matter OTA requestor applies images with esp_ota_set_boot_partition(),
 * which is exactly what the ESP-IDF bootloader needs. On devices still running
 * the stock Shelly OS loader (older installs) that loader ignores the IDF
 * otadata format, so mirror the applied slot into its SH0S boot-select too. */
static void shelly_ota_apply_handler(const chip::DeviceLayer::ChipDeviceEvent *event,
                                     intptr_t /*arg*/)
{
    if (event->Type != chip::DeviceLayer::DeviceEventType::kOtaStateChanged) return;
    if (event->OtaStateChanged.newState != chip::DeviceLayer::kOtaApplyComplete) return;
    if (!shelly_loader_present()) return;   /* ESP-IDF bootloader: nothing to do */

    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (!boot) return;
    int slot = (int)boot->subtype - (int)ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    esp_err_t se = shelly_boot_switch_slot(slot);
    ESP_LOGI(TAG, "Matter OTA apply: SH0S boot-select app_%d -> %s",
             slot, esp_err_to_name(se));
}

/* Dynamic endpoint tracking — indexed by script slot */
static uint16_t s_slot_endpoints[SCRIPT_MAX_SLOTS] = {0};

/* Electrical Power Measurement endpoint (Shelly 1PM Gen4 only; 0 = not present) */
static uint16_t s_pm_endpoint[4];   /* 1PM: [0]; 2PM: [0]=ch A, [1]=ch B; Power Strip: outlets 1-4 */
static script_slot_type_t s_slot_types[SCRIPT_MAX_SLOTS] = {SLOT_TYPE_NONE};
static uint8_t s_slot_channels[SCRIPT_MAX_SLOTS] = {0};
static uint8_t s_num_slots = 0;


/* ---------------- Binding-mediated command emit ---------------- */

struct BindingCommandData
{
    chip::EndpointId localEndpointId = 1;
    chip::CommandId  commandId       = 0;
    chip::ClusterId  clusterId       = 0;
    bool             isGroup         = false;
    /* level-control payload */
    uint8_t moveMode = 0; /* 0 = up, 1 = down */
    uint8_t rate     = 50;
    uint8_t level    = 0; /* for MoveToLevel */
    uint16_t transitionTime = 0; /* 1/10th seconds */
    /* color-temperature payload */
    uint16_t colorTempMireds = 0;
    uint16_t colorTempRate   = 0;
};


/* ------------- Multicast helpers (no CASE session needed) ------------- */

/* Dump the switch's own group security state for one fabric.  Called when a
 * multicast Invoke fails so we can see WHY GetKeyContext() returned nullptr
 * (err=d8 / CHIP_ERROR_NOT_FOUND): missing GroupKeyMap entry, missing KeySet,
 * or a keyset with no usable key. Reads exactly what GetKeyContext() uses. */
static void dump_group_state(chip::FabricIndex fabric, chip::GroupId group)
{
    using chip::Credentials::GroupDataProvider;
    GroupDataProvider *p = chip::Credentials::GetGroupDataProvider();
    if (p == nullptr) {
        ESP_LOGE(TAG, "  GROUP-DIAG: GroupDataProvider is null");
        return;
    }

    ESP_LOGW(TAG, "  GROUP-DIAG fabric=%u group=0x%04X:", fabric, group);

    // GroupKeyMap: group_id -> keyset_id
    auto *itMap = p->IterateGroupKeys(fabric);
    if (itMap) {
        GroupDataProvider::GroupKey gk;
        bool any = false;
        while (itMap->Next(gk)) {
            any = true;
            ESP_LOGW(TAG, "    GroupKeyMap: group=0x%04X -> keyset=%u", gk.group_id, gk.keyset_id);
        }
        if (!any) ESP_LOGE(TAG, "    GroupKeyMap: EMPTY (no group->keyset mapping!)");
        itMap->Release();
    } else {
        ESP_LOGE(TAG, "    GroupKeyMap: iterator null");
    }

    // KeySets stored for this fabric
    auto *itKs = p->IterateKeySets(fabric);
    if (itKs) {
        GroupDataProvider::KeySet ks;
        bool any = false;
        while (itKs->Next(ks)) {
            any = true;
            ESP_LOGW(TAG, "    KeySet id=%u num_keys=%u policy=%u",
                     ks.keyset_id, ks.num_keys_used, (unsigned) ks.policy);
        }
        if (!any) ESP_LOGE(TAG, "    KeySet: NONE stored");
        itKs->Release();
    } else {
        ESP_LOGE(TAG, "    KeySet: iterator null");
    }

    // The exact call the sender makes to encrypt the group message
    auto *kc = p->GetKeyContext(fabric, group);
    if (kc) {
        ESP_LOGW(TAG, "    GetKeyContext: OK (key found)");
        kc->Release();
    } else {
        ESP_LOGE(TAG, "    GetKeyContext: NULL -> this is the err=d8 cause");
    }
}

/* The SENDER must also have the group registered in its own GroupInfo table:
 * SessionManager::PrepareMessage calls GetGroupInfo() to build the multicast
 * address, and returns CHIP_ERROR_NOT_FOUND (err=d8) if it's missing.  The
 * setup script only runs Groups::AddGroup on the lamps, never on the switch,
 * so we register the group here (idempotent).  Uses default flags = per-group
 * multicast address, matching the lamp's AddGroup entry. */
static void ensure_group_info(chip::FabricIndex fabric, chip::GroupId group)
{
    using chip::Credentials::GroupDataProvider;
    GroupDataProvider *p = chip::Credentials::GetGroupDataProvider();
    if (p == nullptr) return;

    GroupDataProvider::GroupInfo info;
    if (p->GetGroupInfo(fabric, group, info) == CHIP_NO_ERROR) return;  // already present

    GroupDataProvider::GroupInfo newInfo(group, "grp");
    CHIP_ERROR err = p->SetGroupInfo(fabric, newInfo);
    ESP_LOGI(TAG, "ensure_group_info: register group 0x%04X fabric=%u -> err=%" CHIP_ERROR_FORMAT,
             group, fabric, err.Format());
}

static void send_onoff_multicast(const BindingCommandData &d, const Binding::TableEntry &b)
{
    ensure_group_info(b.fabricIndex, b.groupId);
    auto *em = &chip::Server::GetInstance().GetExchangeManager();
    CHIP_ERROR err = CHIP_NO_ERROR;
    if (d.commandId == OnOff::Commands::Toggle::Id) {
        OnOff::Commands::Toggle::Type cmd;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == OnOff::Commands::On::Id) {
        OnOff::Commands::On::Type cmd;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == OnOff::Commands::Off::Id) {
        OnOff::Commands::Off::Type cmd;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    }
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "send_onoff_multicast FAILED: fabric=%u group=0x%04X cmd=0x%lx err=%" CHIP_ERROR_FORMAT,
                 b.fabricIndex, b.groupId, (unsigned long)d.commandId, err.Format());
        dump_group_state(b.fabricIndex, b.groupId);
    } else {
        ESP_LOGI(TAG, "send_onoff_multicast OK: fabric=%u group=0x%04X cmd=0x%lx",
                 b.fabricIndex, b.groupId, (unsigned long)d.commandId);
    }
}

static void send_level_multicast(const BindingCommandData &d, const Binding::TableEntry &b)
{
    ensure_group_info(b.fabricIndex, b.groupId);
    auto *em = &chip::Server::GetInstance().GetExchangeManager();
    CHIP_ERROR err = CHIP_NO_ERROR;
    if (d.commandId == LevelControl::Commands::MoveWithOnOff::Id) {
        LevelControl::Commands::MoveWithOnOff::Type cmd;
        cmd.moveMode = (d.moveMode == 0) ? LevelControl::MoveModeEnum::kUp
                                         : LevelControl::MoveModeEnum::kDown;
        cmd.rate.SetNonNull(d.rate);
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == LevelControl::Commands::MoveToLevelWithOnOff::Id) {
        LevelControl::Commands::MoveToLevelWithOnOff::Type cmd;
        cmd.level = d.level;
        cmd.transitionTime.SetNonNull(d.transitionTime);
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == LevelControl::Commands::Stop::Id) {
        LevelControl::Commands::Stop::Type cmd;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    }
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "send_level_multicast FAILED: fabric=%u group=0x%04X err=%" CHIP_ERROR_FORMAT,
                 b.fabricIndex, b.groupId, err.Format());
    } else {
        ESP_LOGI(TAG, "send_level_multicast OK: fabric=%u group=0x%04X",
                 b.fabricIndex, b.groupId);
    }
}

static void send_colorcontrol_multicast(const BindingCommandData &d, const Binding::TableEntry &b)
{
    ensure_group_info(b.fabricIndex, b.groupId);
    auto *em = &chip::Server::GetInstance().GetExchangeManager();
    CHIP_ERROR err = CHIP_NO_ERROR;
    if (d.commandId == ColorControl::Commands::MoveToColorTemperature::Id) {
        ColorControl::Commands::MoveToColorTemperature::Type cmd;
        cmd.colorTemperatureMireds = d.colorTempMireds;
        cmd.transitionTime = 0;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == ColorControl::Commands::MoveColorTemperature::Id) {
        ColorControl::Commands::MoveColorTemperature::Type cmd;
        cmd.moveMode = (d.moveMode == 0)
            ? ColorControl::HueMoveMode::kUp
            : ColorControl::HueMoveMode::kDown;
        cmd.rate = d.colorTempRate;
        cmd.colorTemperatureMinimumMireds = 0;
        cmd.colorTemperatureMaximumMireds = 0;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    } else if (d.commandId == ColorControl::Commands::StopMoveStep::Id) {
        ColorControl::Commands::StopMoveStep::Type cmd;
        err = chip::Controller::InvokeGroupCommandRequest(em, b.fabricIndex, b.groupId, cmd);
    }
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "send_colorcontrol_multicast FAILED: fabric=%u group=0x%04X err=%" CHIP_ERROR_FORMAT,
                 b.fabricIndex, b.groupId, err.Format());
    } else {
        ESP_LOGI(TAG, "send_colorcontrol_multicast OK: fabric=%u group=0x%04X cmd=0x%lx",
                 b.fabricIndex, b.groupId, (unsigned long)d.commandId);
    }
}

/* ------------- Direct-send via FindOrEstablishSession ------------- */
/*
 * Uses FindOrEstablishSession directly for unicast commands, so that
 * in the OnDeviceConnected callback we immediately send the command
 * via InvokeCommandRequest.
 *
 * FindOrEstablishSession hands back a cached CASE session, which may have died
 * without either side noticing (peer rebooted, changed its IPv6 address, or the
 * route went away). MRP only concludes that after five retransmissions, ~35 s,
 * by which time the command is long irrelevant for a wall switch. So the invoke
 * carries a short response timeout and the command is sent once more over a
 * freshly established session.
 *
 * Resending is only safe when the peer never got the first attempt: Toggle is
 * not idempotent, and a duplicate reaching the lamp shows up as "switches on
 * and immediately off again". Two things guard against that:
 *
 *   - the peer must not have acknowledged the first attempt. Every received
 *     message, including a bare MRP ack, bumps the session's peer-activity
 *     timestamp, so a timestamp newer than our send means the command did
 *     arrive and only its response was lost.
 *   - the dead session is evicted instead of marked defunct. Defunct leaves the
 *     original message in the MRP retransmit table and flips back to active as
 *     soon as the peer reappears, so the first attempt still gets delivered
 *     alongside the retry. Eviction aborts the exchange and clears that table.
 *
 * Those two guards are also what makes a short timeout safe. It is well below
 * the peer's MRP budget, so a lamp that is merely slow may well be reached by
 * the original attempt - but then it acked us and the guard above suppresses
 * the resend, leaving a single command either way. The timeout is therefore set
 * by how long a wall switch may feel unresponsive, not by MRP.
 */

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD && CONFIG_OPENTHREAD_DNS_CLIENT
/*
 * A bound peer is resolved through the DNS server the SRP client picked, which
 * is one of the unicast DNS/SRP servers in the Thread Network Data. With
 * several border routers that server may not answer for a peer registered at
 * another border router (it has to find it through LAN mDNS), so discovery
 * times out although the peer is registered and reachable.
 *
 * Point the DNS client at the next unicast DNS/SRP server in the Network Data
 * (enterprise 44970, service data 0x5d, address in the service or server data).
 * Returns true when the server changed, i.e. another resolve is worth a try.
 * The choice holds until the SRP client selects a new server.
 */
static bool dns_switch_to_next_server()
{
    constexpr uint32_t kThreadEnterpriseNumber = 44970u;
    constexpr uint8_t  kDnsSrpUnicast          = 0x5d;
    constexpr uint8_t  kMaxServers             = 8;

    otIp6Address servers[kMaxServers];
    uint8_t count    = 0;
    int     current  = -1;
    int     next     = -1;

    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance != nullptr) {
        otNetworkDataIterator it = OT_NETWORK_DATA_ITERATOR_INIT;
        otServiceConfig svc;
        while (count < kMaxServers && otNetDataGetNextService(instance, &it, &svc) == OT_ERROR_NONE) {
            if (svc.mEnterpriseNumber != kThreadEnterpriseNumber || svc.mServiceDataLength < 1 ||
                svc.mServiceData[0] != kDnsSrpUnicast) {
                continue;
            }
            const uint8_t *addr = nullptr;
            if (svc.mServiceDataLength >= 1 + sizeof(otIp6Address)) {
                addr = &svc.mServiceData[1];
            } else if (svc.mServerConfig.mServerDataLength >= sizeof(otIp6Address)) {
                addr = svc.mServerConfig.mServerData;
            }
            if (addr == nullptr) {
                continue;
            }
            otIp6Address a;
            memcpy(a.mFields.m8, addr, sizeof(a.mFields.m8));
            bool seen = false;
            for (uint8_t i = 0; i < count; i++) {
                seen = seen || otIp6IsAddressEqual(&servers[i], &a);
            }
            if (!seen) {
                servers[count++] = a;
            }
        }

        otDnsQueryConfig cfg = *otDnsClientGetDefaultConfig(instance);
        for (uint8_t i = 0; i < count; i++) {
            if (otIp6IsAddressEqual(&servers[i], &cfg.mServerSockAddr.mAddress)) {
                current = i;
            }
        }
        if (count > 1 || (count == 1 && current < 0)) {
            next = (current + 1) % count;
            cfg.mServerSockAddr.mAddress = servers[next];
            otDnsClientSetDefaultConfig(instance, &cfg);
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

    if (next < 0) {
        ESP_LOGW(TAG, "DNS: no other DNS/SRP server in the Network Data (%u found)", count);
        return false;
    }
    char str[OT_IP6_ADDRESS_STRING_SIZE];
    otIp6AddressToString(&servers[next], str, sizeof(str));
    ESP_LOGW(TAG, "DNS: switched to DNS/SRP server %u of %u: %s", next + 1, count, str);
    return true;
}

/*
 * Every command waiting on the same peer lookup fails at the same moment. Only
 * the first failure switches the server; the others retry against the server it
 * picked, instead of each switching once more and ending up back on the server
 * that just failed.
 */
static constexpr int64_t kDnsSwitchHoldUs = 5 * 1000 * 1000;
static int64_t s_dns_switch_us = 0;

static bool dns_use_next_server()
{
    const int64_t now = esp_timer_get_time();
    if (s_dns_switch_us != 0 && now - s_dns_switch_us < kDnsSwitchHoldUs) {
        return true;
    }
    if (!dns_switch_to_next_server()) {
        return false;
    }
    s_dns_switch_us = now;
    return true;
}
#endif

static constexpr uint32_t kInvokeResponseTimeoutMs = 1500;

struct DirectSendCtx {
    BindingCommandData cmd;
    Binding::TableEntry entry;
    chip::Callback::Callback<chip::OnDeviceConnected> connCb;
    chip::Callback::Callback<chip::OnDeviceConnectionFailure> failCb;
    chip::SessionHolder session;
    /* Peer activity seen when the command went out; zero if nothing was sent. */
    chip::System::Clock::Timestamp peerActivityAtSend = chip::System::Clock::kZero;
    bool retried = false;
    bool dnsServerSwitched = false;
    /* Still waiting for a session, nothing handed to the peer yet. */
    bool waiting = true;
    /* A newer command for the same peer and cluster replaced this one. */
    bool superseded = false;
    DirectSendCtx *next = nullptr;

    static DirectSendCtx *s_list;

    DirectSendCtx(const BindingCommandData &d, const Binding::TableEntry &e)
        : cmd(d), entry(e),
          connCb(OnConn, this), failCb(OnFail, this)
    {
        /* While a peer cannot be reached every press waits on the same lookup,
         * and all of them would be sent together once it succeeds - several
         * toggles in a row. Only the newest press per peer and cluster goes out. */
        for (DirectSendCtx *o = s_list; o != nullptr; o = o->next) {
            if (o->waiting && !o->superseded && o->entry.fabricIndex == e.fabricIndex &&
                o->entry.nodeId == e.nodeId && o->entry.remote == e.remote &&
                o->cmd.clusterId == d.clusterId) {
                o->superseded = true;
                ESP_LOGW(TAG, "DirectSend: newer command for [%u:0x%llx] cluster 0x%lx "
                              "replaces the one still waiting for a session",
                         e.fabricIndex, (unsigned long long) e.nodeId,
                         (unsigned long) d.clusterId);
            }
        }
        next   = s_list;
        s_list = this;
    }

    ~DirectSendCtx()
    {
        for (DirectSendCtx **pp = &s_list; *pp != nullptr; pp = &(*pp)->next) {
            if (*pp == this) {
                *pp = next;
                break;
            }
        }
    }

    chip::ScopedNodeId Peer() const {
        return chip::ScopedNodeId(entry.nodeId, entry.fabricIndex);
    }

    chip::System::Clock::Timestamp PeerActivity() const {
        auto handle = session.Get();
        if (handle.HasValue() && handle.Value()->IsSecureSession()) {
            return handle.Value()->AsSecureSession()->GetLastPeerActivityTime();
        }
        return chip::System::Clock::kZero;
    }

    template <typename CommandT>
    CHIP_ERROR Send(chip::Messaging::ExchangeManager &em,
                    const chip::SessionHandle &sh, const CommandT &c)
    {
        DirectSendCtx *self = this;
        peerActivityAtSend  = PeerActivity();
        return chip::Controller::InvokeCommandRequest(
            &em, sh, entry.remote, c,
            [self](const chip::app::ConcreteCommandPath & path,
                   const chip::app::StatusIB & /*status*/,
                   const auto & /*response*/) {
                ESP_LOGI(TAG, "Invoke success ep=%u cmd=0x%lx",
                         path.mEndpointId, (unsigned long) path.mCommandId);
                chip::Platform::Delete(self);
            },
            [self](CHIP_ERROR err) { self->OnInvokeFailure(err); },
            chip::NullOptional,
            chip::MakeOptional(chip::System::Clock::Milliseconds32(kInvokeResponseTimeoutMs)));
    }

    void OnInvokeFailure(CHIP_ERROR err)
    {
        const chip::ScopedNodeId peer = Peer();
        ESP_LOGW(TAG, "Invoke failure [%u:0x%llx]: %" CHIP_ERROR_FORMAT,
                 peer.GetFabricIndex(),
                 (unsigned long long) peer.GetNodeId(), err.Format());

        if (retried) {
            ESP_LOGE(TAG, "DirectSend: giving up, the retry over a fresh session failed too");
            chip::Platform::Delete(this);
            return;
        }

        /* Held for as long as the raw pointer below is used. */
        auto handle = session.Get();
        chip::Transport::SecureSession *secure = nullptr;
        if (handle.HasValue() && handle.Value()->IsSecureSession()) {
            secure = handle.Value()->AsSecureSession();
        }

        if (peerActivityAtSend != chip::System::Clock::kZero && secure != nullptr &&
            secure->GetLastPeerActivityTime() > peerActivityAtSend) {
            ESP_LOGW(TAG, "DirectSend: peer acked the command but never answered, "
                          "not resending to avoid a duplicate");
            chip::Platform::Delete(this);
            return;
        }
        retried = true;
        waiting = true;

        if (secure != nullptr) {
            /* Evict, do not just mark defunct: eviction aborts the exchange and
             * clears the MRP retransmit table, so the timed-out attempt can no
             * longer reach the peer next to the retry. */
            secure->MarkForEviction();
        }
        session.Release();

        ESP_LOGW(TAG, "DirectSend: session was dead, aborted the attempt and retrying over a fresh CASE session");
        /* Deferred: the failure can reach us from inside a session-setup
         * callback, which must not re-enter FindOrEstablishSession. */
        CHIP_ERROR sched = chip::DeviceLayer::PlatformMgr().ScheduleWork(
            RetryWorker, reinterpret_cast<intptr_t>(this));
        if (sched != CHIP_NO_ERROR) {
            ESP_LOGE(TAG, "DirectSend: cannot schedule retry: %" CHIP_ERROR_FORMAT, sched.Format());
            chip::Platform::Delete(this);
        }
    }

    static void RetryWorker(intptr_t arg)
    {
        auto *self = reinterpret_cast<DirectSendCtx *>(arg);
        if (self->superseded) {
            chip::Platform::Delete(self);
            return;
        }
        chip::Server::GetInstance().GetCASESessionManager()->
            FindOrEstablishSession(self->Peer(), &self->connCb, &self->failCb);
    }

    static void OnConn(void *raw, chip::Messaging::ExchangeManager &em,
                       const chip::SessionHandle &sh)
    {
        auto *self = static_cast<DirectSendCtx *>(raw);
        if (self->superseded) {
            chip::Platform::Delete(self);
            return;
        }
        self->waiting = false;
        auto &d = self->cmd;
        auto &b = self->entry;
        ESP_LOGI(TAG, "DirectSend: session ready -> remote ep %u cluster 0x%lx cmd 0x%lx",
                 b.remote, (unsigned long)d.clusterId, (unsigned long)d.commandId);

        self->session.Grab(sh);

        bool dispatched = true;
        CHIP_ERROR err = CHIP_NO_ERROR;

        if (d.clusterId == OnOff::Id) {
            if (d.commandId == OnOff::Commands::Toggle::Id) {
                OnOff::Commands::Toggle::Type c;
                err = self->Send(em, sh, c);
            } else if (d.commandId == OnOff::Commands::On::Id) {
                OnOff::Commands::On::Type c;
                err = self->Send(em, sh, c);
            } else if (d.commandId == OnOff::Commands::Off::Id) {
                OnOff::Commands::Off::Type c;
                err = self->Send(em, sh, c);
            } else {
                dispatched = false;
            }
        } else if (d.clusterId == LevelControl::Id) {
            if (d.commandId == LevelControl::Commands::MoveWithOnOff::Id) {
                LevelControl::Commands::MoveWithOnOff::Type c;
                c.moveMode = (d.moveMode == 0) ? LevelControl::MoveModeEnum::kUp
                                               : LevelControl::MoveModeEnum::kDown;
                c.rate.SetNonNull(d.rate);
                err = self->Send(em, sh, c);
            } else if (d.commandId == LevelControl::Commands::MoveToLevelWithOnOff::Id) {
                LevelControl::Commands::MoveToLevelWithOnOff::Type c;
                c.level = d.level;
                c.transitionTime.SetNonNull(d.transitionTime);
                err = self->Send(em, sh, c);
            } else if (d.commandId == LevelControl::Commands::Stop::Id) {
                LevelControl::Commands::Stop::Type c;
                err = self->Send(em, sh, c);
            } else {
                dispatched = false;
            }
        } else if (d.clusterId == ColorControl::Id) {
            if (d.commandId == ColorControl::Commands::MoveToColorTemperature::Id) {
                ColorControl::Commands::MoveToColorTemperature::Type c;
                c.colorTemperatureMireds = d.colorTempMireds;
                c.transitionTime = 0;
                err = self->Send(em, sh, c);
            } else if (d.commandId == ColorControl::Commands::MoveColorTemperature::Id) {
                ColorControl::Commands::MoveColorTemperature::Type c;
                c.moveMode = (d.moveMode == 0)
                    ? ColorControl::HueMoveMode::kUp
                    : ColorControl::HueMoveMode::kDown;
                c.rate = d.colorTempRate;
                c.colorTemperatureMinimumMireds = 0;
                c.colorTemperatureMaximumMireds = 0;
                err = self->Send(em, sh, c);
            } else if (d.commandId == ColorControl::Commands::StopMoveStep::Id) {
                ColorControl::Commands::StopMoveStep::Type c;
                err = self->Send(em, sh, c);
            } else {
                dispatched = false;
            }
        } else {
            dispatched = false;
        }

        if (!dispatched) {
            ESP_LOGW(TAG, "DirectSend: unsupported cluster 0x%lx cmd 0x%lx",
                     (unsigned long) d.clusterId, (unsigned long) d.commandId);
            chip::Platform::Delete(self);
        } else if (err != CHIP_NO_ERROR) {
            /* Nothing was handed to CHIP, so no callback will ever fire and
             * nothing reached the peer either. */
            self->peerActivityAtSend = chip::System::Clock::kZero;
            self->OnInvokeFailure(err);
        }
    }

    static void OnFail(void *raw, const chip::ScopedNodeId &peer, CHIP_ERROR err)
    {
        ESP_LOGE(TAG, "DirectSend: CASE failed [%u:0x%llx]: %" CHIP_ERROR_FORMAT,
                 peer.GetFabricIndex(),
                 (unsigned long long)peer.GetNodeId(),
                 err.Format());
        auto *self = static_cast<DirectSendCtx *>(raw);
        if (self->superseded) {
            chip::Platform::Delete(self);
            return;
        }
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD && CONFIG_OPENTHREAD_DNS_CLIENT
        /* A discovery timeout usually means the DNS server did not answer for
         * this peer: ask the next DNS/SRP server once. Deferred like the
         * invoke retry, since this runs inside a session-setup callback. */
        if (err == CHIP_ERROR_TIMEOUT && !self->dnsServerSwitched && dns_use_next_server()) {
            self->dnsServerSwitched = true;
            ESP_LOGW(TAG, "DirectSend: resolving [%u:0x%llx] again via the next DNS server",
                     peer.GetFabricIndex(), (unsigned long long)peer.GetNodeId());
            if (chip::DeviceLayer::PlatformMgr().ScheduleWork(
                    RetryWorker, reinterpret_cast<intptr_t>(self)) == CHIP_NO_ERROR) {
                return;
            }
            ESP_LOGE(TAG, "DirectSend: cannot schedule the resolve retry");
        }
#endif
        chip::Platform::Delete(self);
    }
};

DirectSendCtx *DirectSendCtx::s_list = nullptr;

static void expire_peer_sessions(const chip::ScopedNodeId &peer)
{
    ESP_LOGW(TAG, "Expiring cached session to bound peer [%u:0x%llx]",
             peer.GetFabricIndex(), (unsigned long long) peer.GetNodeId());
    chip::Server::GetInstance().GetSecureSessionManager().ExpireAllSessions(peer);
}

static void expire_bound_peer_sessions()
{
    for (const auto &e : Binding::Table::GetInstance()) {
        if (e.type != Binding::MATTER_UNICAST_BINDING) {
            continue;
        }
        expire_peer_sessions(chip::ScopedNodeId(e.nodeId, e.fabricIndex));
    }
}

/* ------------- Thread prefix changes invalidate cached sessions ------------- */
/*
 * A peer's IPv6 address is resolved once, while the CASE session is being
 * established, and never refreshed for as long as that session stays in the
 * table - which can be days, since sessions are only evicted when the table
 * runs out of room. Border routers hand out a randomly generated on-mesh
 * prefix, so a border router restart re-addresses every node in the network and
 * leaves us sending to an address nobody listens on, noticed only when an
 * invoke times out.
 *
 * OpenThread reports network-data changes, which is where on-mesh prefixes
 * live, so compare the prefixes against the previous set and expire the
 * sessions to all bound peers when they differ. The first press after a prefix
 * change then pays one CASE handshake instead of an invoke timeout.
 */
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
static uint32_t s_onmesh_prefix_hash  = 0;
static bool     s_onmesh_prefix_known = false;

static uint32_t onmesh_prefix_hash()
{
    uint32_t hash = 2166136261u;   /* FNV-1a */

    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance != nullptr) {
        otNetworkDataIterator it = OT_NETWORK_DATA_ITERATOR_INIT;
        otBorderRouterConfig cfg;
        while (otNetDataGetNextOnMeshPrefix(instance, &it, &cfg) == OT_ERROR_NONE) {
            for (uint8_t byte : cfg.mPrefix.mPrefix.mFields.m8) {
                hash = (hash ^ byte) * 16777619u;
            }
            hash = (hash ^ cfg.mPrefix.mLength) * 16777619u;
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

    return hash;
}

static void thread_netdata_handler(const chip::DeviceLayer::ChipDeviceEvent *event,
                                   intptr_t /*arg*/)
{
    if (event->Type != chip::DeviceLayer::DeviceEventType::kThreadStateChange) return;
    if (!event->ThreadStateChange.NetDataChanged) return;

    uint32_t hash = onmesh_prefix_hash();
    if (s_onmesh_prefix_known && hash == s_onmesh_prefix_hash) return;

    bool changed = s_onmesh_prefix_known;
    s_onmesh_prefix_hash  = hash;
    s_onmesh_prefix_known = true;
    if (!changed) return;   /* first observation, nothing cached to invalidate */

    ESP_LOGW(TAG, "Thread on-mesh prefixes changed, peer addresses are stale");
    expire_bound_peer_sessions();
}
#endif /* CHIP_DEVICE_CONFIG_ENABLE_THREAD */

/* ------------------- Reachability keepalive ------------------- */
/*
 * A prefix change is not the only way a cached session goes stale: the peer can
 * reboot, or move to another parent and take a new RLOC with it. Nothing tells
 * us, because a lamp without a subscription to us never sends anything, and CHIP
 * only refreshes a peer address from messages it receives.
 *
 * So poll: read one global attribute (ClusterRevision, two bytes) from the bound
 * cluster of every unicast peer, and drop the session when that read fails. A
 * read is idempotent, unlike Toggle, so a lost keepalive costs nothing and the
 * ReadClient is gone again as soon as the answer is in - no subscription state
 * on either side, which matters because a Matter device only has to support
 * three subscriptions per fabric and the controller needs those itself.
 *
 * The read goes to the bound endpoint and cluster on purpose: that is where the
 * controller granted us access, so it cannot fail on ACL where a command would
 * have succeeded.
 */
static constexpr uint32_t kKeepaliveDefaultSeconds = 600;
static constexpr uint8_t  kKeepaliveMaxPeers       = 8;

static uint32_t s_keepalive_seconds = kKeepaliveDefaultSeconds;


static void keepalive_expire_worker(intptr_t arg)
{
    auto *peer = reinterpret_cast<chip::ScopedNodeId *>(arg);
    expire_peer_sessions(*peer);
    chip::Platform::Delete(peer);
}

/* Deferred: the failure arrives while the ReadClient is still on the stack. */
static void keepalive_expire_later(const chip::ScopedNodeId &peer)
{
    auto *copy = chip::Platform::New<chip::ScopedNodeId>(peer);
    if (copy == nullptr) {
        return;
    }
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        keepalive_expire_worker, reinterpret_cast<intptr_t>(copy));
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Keepalive: cannot schedule session eviction: %" CHIP_ERROR_FORMAT,
                 err.Format());
        chip::Platform::Delete(copy);
    }
}

struct KeepaliveCtx {
    chip::ScopedNodeId peer;
    chip::EndpointId   remote;
    chip::ClusterId    cluster;
    chip::Callback::Callback<chip::OnDeviceConnected> connCb;
    chip::Callback::Callback<chip::OnDeviceConnectionFailure> failCb;

    KeepaliveCtx(const chip::ScopedNodeId &p, chip::EndpointId ep, chip::ClusterId c)
        : peer(p), remote(ep), cluster(c), connCb(OnConn, this), failCb(OnFail, this) {}

    static void OnConn(void *raw, chip::Messaging::ExchangeManager &em,
                       const chip::SessionHandle &sh)
    {
        auto *self = static_cast<KeepaliveCtx *>(raw);
        const chip::ScopedNodeId peer = self->peer;

        CHIP_ERROR err = chip::Controller::ReadAttribute<uint16_t>(
            &em, sh, self->remote, self->cluster,
            chip::app::Clusters::Globals::Attributes::ClusterRevision::Id,
            [peer](const chip::app::ConcreteDataAttributePath & /*path*/,
                   const uint16_t & /*value*/) {
                ESP_LOGD(TAG, "Keepalive: peer [%u:0x%llx] answered",
                         peer.GetFabricIndex(), (unsigned long long) peer.GetNodeId());
            },
            [peer](const chip::app::ConcreteDataAttributePath * /*path*/, CHIP_ERROR err) {
                ESP_LOGW(TAG, "Keepalive: peer [%u:0x%llx] unreachable (%" CHIP_ERROR_FORMAT
                              "), dropping its cached session",
                         peer.GetFabricIndex(), (unsigned long long) peer.GetNodeId(),
                         err.Format());
                keepalive_expire_later(peer);
            });

        if (err != CHIP_NO_ERROR) {
            ESP_LOGW(TAG, "Keepalive: read to [%u:0x%llx] not started: %" CHIP_ERROR_FORMAT,
                     peer.GetFabricIndex(), (unsigned long long) peer.GetNodeId(),
                     err.Format());
        }
        /* The callbacks above capture the peer by value, so nothing here is
         * needed once the read is handed to CHIP. */
        chip::Platform::Delete(self);
    }

    static void OnFail(void *raw, const chip::ScopedNodeId &peer, CHIP_ERROR err)
    {
        ESP_LOGW(TAG, "Keepalive: no session to [%u:0x%llx]: %" CHIP_ERROR_FORMAT,
                 peer.GetFabricIndex(), (unsigned long long) peer.GetNodeId(), err.Format());
        chip::Platform::Delete(static_cast<KeepaliveCtx *>(raw));
    }
};

static void keepalive_timer(chip::System::Layer *layer, void *arg);

static void keepalive_reschedule()
{
    chip::DeviceLayer::SystemLayer().CancelTimer(keepalive_timer, nullptr);
    if (s_keepalive_seconds == 0) {
        return;
    }
    CHIP_ERROR err = chip::DeviceLayer::SystemLayer().StartTimer(
        chip::System::Clock::Seconds32(s_keepalive_seconds), keepalive_timer, nullptr);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Keepalive: cannot start timer: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

static void keepalive_probe_peers()
{
    chip::NodeId probed[kKeepaliveMaxPeers];
    uint8_t count = 0;

    for (const auto &e : Binding::Table::GetInstance()) {
        if (e.type != Binding::MATTER_UNICAST_BINDING) {
            continue;
        }
        /* One probe per peer, however many endpoints are bound to it. */
        bool seen = false;
        for (uint8_t i = 0; i < count; i++) {
            if (probed[i] == e.nodeId) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }
        if (count == kKeepaliveMaxPeers) {
            ESP_LOGW(TAG, "Keepalive: more than %u bound peers, skipping the rest",
                     (unsigned) kKeepaliveMaxPeers);
            break;
        }
        probed[count++] = e.nodeId;

        auto *ctx = chip::Platform::New<KeepaliveCtx>(
            chip::ScopedNodeId(e.nodeId, e.fabricIndex), e.remote,
            e.clusterId.value_or(OnOff::Id));
        if (ctx == nullptr) {
            ESP_LOGE(TAG, "Keepalive: OOM KeepaliveCtx");
            return;
        }
        chip::Server::GetInstance().GetCASESessionManager()->
            FindOrEstablishSession(ctx->peer, &ctx->connCb, &ctx->failCb);
    }
}

static void keepalive_timer(chip::System::Layer * /*layer*/, void * /*arg*/)
{
    keepalive_probe_peers();
    keepalive_reschedule();
}

static void keepalive_apply_worker(intptr_t /*arg*/)
{
    keepalive_reschedule();
}

static void keepalive_init()
{
    uint32_t v = 0;
    if (settings_keepalive_get(&v)) {
        s_keepalive_seconds = v;
    }
    ESP_LOGI(TAG, "Binding keepalive interval = %lu s (0 = off)",
             (unsigned long) s_keepalive_seconds);

    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(keepalive_apply_worker, 0);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Keepalive: cannot schedule start: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

extern "C" uint32_t matter_keepalive_interval_get(void)
{
    return s_keepalive_seconds;
}

extern "C" esp_err_t matter_keepalive_interval_set(uint32_t seconds)
{
    esp_err_t err = settings_keepalive_set(seconds);
    if (err != ESP_OK) {
        return err;
    }

    s_keepalive_seconds = seconds;
    ESP_LOGI(TAG, "Binding keepalive interval saved: %lu s", (unsigned long) seconds);
    CHIP_ERROR cerr = chip::DeviceLayer::PlatformMgr().ScheduleWork(keepalive_apply_worker, 0);
    return (cerr == CHIP_NO_ERROR) ? ESP_OK : ESP_FAIL;
}

static void SwitchWorkerFunction(intptr_t context)
{
    BindingCommandData *d = reinterpret_cast<BindingCommandData *>(context);
    uint32_t sent  = 0;
    uint32_t total = 0;

    for (const auto & e : Binding::Table::GetInstance()) {
        total++;
        ESP_LOGI(TAG, "BindingTable[%lu]: type=%u local=%u remote=%u "
                 "nodeId=0x%llx group=%u cluster=0x%lx fabric=%u",
                 (unsigned long) total,
                 (unsigned) e.type, e.local, e.remote,
                 (unsigned long long) e.nodeId,
                 (unsigned) e.groupId,
                 (unsigned long) e.clusterId.value_or(0),
                 (unsigned) e.fabricIndex);

        if (e.local != d->localEndpointId) continue;
        if (e.clusterId.has_value() && e.clusterId.value() != d->clusterId) continue;

        if (e.type == Binding::MATTER_UNICAST_BINDING) {
            auto *ctx = chip::Platform::New<DirectSendCtx>(*d, e);
            if (!ctx) {
                ESP_LOGE(TAG, "SwitchWorker: OOM DirectSendCtx");
                continue;
            }
            chip::ScopedNodeId peer(e.nodeId, e.fabricIndex);
            ESP_LOGI(TAG, "SwitchWorker: FindOrEstablishSession [%u:0x%llx]",
                     peer.GetFabricIndex(),
                     (unsigned long long) peer.GetNodeId());
            chip::Server::GetInstance().GetCASESessionManager()->
                FindOrEstablishSession(peer, &ctx->connCb, &ctx->failCb);
            sent++;
        } else if (e.type == Binding::MATTER_MULTICAST_BINDING) {
            if (d->clusterId == OnOff::Id)              send_onoff_multicast(*d, e);
            else if (d->clusterId == LevelControl::Id)  send_level_multicast(*d, e);
            else if (d->clusterId == ColorControl::Id)  send_colorcontrol_multicast(*d, e);
            sent++;
        }
    }

    ESP_LOGI(TAG, "SwitchWorker: ep=%u cluster=0x%lx cmd=0x%lx total=%lu sent=%lu",
             d->localEndpointId, (unsigned long) d->clusterId,
             (unsigned long) d->commandId, (unsigned long) total, (unsigned long) sent);
    if (sent == 0) {
        ESP_LOGW(TAG, "SwitchWorker: no matching binding entries for ep=%u",
                 d->localEndpointId);
    }
    chip::Platform::Delete(d);
}

/* Hands the command to the Matter task. Owns d: on failure it is released here,
 * otherwise SwitchWorkerFunction releases it. */
static void schedule_switch_work(BindingCommandData *d)
{
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        SwitchWorkerFunction, reinterpret_cast<intptr_t>(d));
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "switch_send: cannot schedule work: %" CHIP_ERROR_FORMAT, err.Format());
        chip::Platform::Delete(d);
    }
}

static void switch_send(uint16_t local_ep, chip::ClusterId cluster, chip::CommandId cmd,
                        uint8_t move_mode = 0, uint8_t rate = 50)
{
    ESP_LOGI(TAG, "switch_send ep=%u cluster=0x%lx cmd=0x%lx",
             local_ep, (unsigned long) cluster, (unsigned long) cmd);
    BindingCommandData *d = chip::Platform::New<BindingCommandData>();
    d->localEndpointId = local_ep;
    d->clusterId       = cluster;
    d->commandId       = cmd;
    d->moveMode        = move_mode;
    d->rate            = rate;
    schedule_switch_work(d);
}

/* ---------------- Public API (C-callable) ---------------- */

/* Guard: ep == 0 means the corresponding endpoint has not yet been created
 * by matter_start(). Defensive: early return so that spurious ISR callbacks
 * right after boot do not crash into chip:: code. */
extern "C" void matter_send_onoff_toggle(uint16_t ep)
{
    if (!ep) return;
    switch_send(ep, OnOff::Id, OnOff::Commands::Toggle::Id);
}

extern "C" void matter_send_onoff_on(uint16_t ep)
{
    if (!ep) return;
    switch_send(ep, OnOff::Id, OnOff::Commands::On::Id);
}

extern "C" void matter_send_onoff_off(uint16_t ep)
{
    if (!ep) return;
    switch_send(ep, OnOff::Id, OnOff::Commands::Off::Id);
}

extern "C" void matter_send_level_move(uint16_t ep, bool up, uint8_t rate)
{
    if (!ep) return;
    /* Some lamps (e.g. IKEA) ignore MoveWithOnOff when the lamp is off.
     * Send an explicit On first when dimming up to work around this. */
    if (up) {
        switch_send(ep, OnOff::Id, OnOff::Commands::On::Id);
    }
    switch_send(ep, LevelControl::Id, LevelControl::Commands::MoveWithOnOff::Id,
                up ? 0 : 1, rate);
}

extern "C" void matter_send_level_stop(uint16_t ep)
{
    if (!ep) return;
    switch_send(ep, LevelControl::Id, LevelControl::Commands::Stop::Id);
}

extern "C" void matter_send_level_move_to_level(uint16_t ep, uint8_t level, uint16_t transition_ds)
{
    if (!ep) return;
    ESP_LOGI(TAG, "move_to_level ep=%u level=%u transition=%u", ep, level, transition_ds);
    BindingCommandData *d = chip::Platform::New<BindingCommandData>();
    d->localEndpointId = ep;
    d->clusterId       = LevelControl::Id;
    d->commandId       = LevelControl::Commands::MoveToLevelWithOnOff::Id;
    d->level           = level;
    d->transitionTime  = transition_ds;
    schedule_switch_work(d);
}

extern "C" void matter_send_color_temp_set(uint16_t ep, uint16_t mireds)
{
    if (!ep) return;
    ESP_LOGI(TAG, "color_temp_set ep=%u mireds=%u", ep, mireds);
    BindingCommandData *d = chip::Platform::New<BindingCommandData>();
    d->localEndpointId = ep;
    d->clusterId       = ColorControl::Id;
    d->commandId       = ColorControl::Commands::MoveToColorTemperature::Id;
    d->colorTempMireds = mireds;
    schedule_switch_work(d);
}

extern "C" void matter_send_color_temp_move(uint16_t ep, bool warmer, uint16_t rate)
{
    if (!ep) return;
    ESP_LOGI(TAG, "color_temp_move ep=%u warmer=%d rate=%u", ep, warmer, rate);
    BindingCommandData *d = chip::Platform::New<BindingCommandData>();
    d->localEndpointId = ep;
    d->clusterId       = ColorControl::Id;
    d->commandId       = ColorControl::Commands::MoveColorTemperature::Id;
    d->moveMode        = warmer ? 0 : 1;  /* 0=Up(warmer/higher mireds), 1=Down(cooler) */
    d->colorTempRate   = rate;
    schedule_switch_work(d);
}

extern "C" void matter_send_color_temp_stop(uint16_t ep)
{
    if (!ep) return;
    ESP_LOGI(TAG, "color_temp_stop ep=%u", ep);
    BindingCommandData *d = chip::Platform::New<BindingCommandData>();
    d->localEndpointId = ep;
    d->clusterId       = ColorControl::Id;
    d->commandId       = ColorControl::Commands::StopMoveStep::Id;
    schedule_switch_work(d);
}



extern "C" void matter_update_temperature_ep(uint16_t endpoint_id, int16_t centi_c)
{
    if (!endpoint_id) return;
    /* Matter 1.5.1 / newer connectedhomeip no longer generates the Get/Set
     * accessors here, so use the esp-matter attribute store update path (locks
     * the stack internally). MeasuredValue is a nullable int16. */
    esp_matter_attr_val_t v = esp_matter_nullable_int16(nullable<int16_t>(centi_c));
    esp_err_t err = attribute::update(endpoint_id, TemperatureMeasurement::Id,
        TemperatureMeasurement::Attributes::MeasuredValue::Id, &v);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "temperature update EP%u failed: %s",
                 endpoint_id, esp_err_to_name(err));
    }
}

extern "C" void matter_update_temperature(int16_t centi_c)
{
    for (int i = 0; i < s_num_slots; i++) {
        if (s_slot_types[i] == SLOT_TYPE_TEMPERATURE)
            matter_update_temperature_ep(s_slot_endpoints[i], centi_c);
    }
}

extern "C" void matter_update_illuminance_ep(uint16_t endpoint_id, float lux)
{
    if (!endpoint_id) return;
    /* Matter encodes illuminance as MeasuredValue = 10000*log10(lux)+1 (uint16,
     * range 1..0xFFFE); 0 means "unknown / too dark". */
    uint16_t measured;
    if (lux <= 0.0f) {
        measured = 0;
    } else {
        double enc = 10000.0 * std::log10((double)lux) + 1.0;
        if (enc < 1.0)      enc = 1.0;
        if (enc > 0xFFFE)   enc = 0xFFFE;
        measured = (uint16_t)enc;
    }
    esp_matter_attr_val_t v = esp_matter_nullable_uint16(nullable<uint16_t>(measured));
    esp_err_t err = attribute::update(endpoint_id, IlluminanceMeasurement::Id,
        IlluminanceMeasurement::Attributes::MeasuredValue::Id, &v);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "illuminance update EP%u failed: %s",
                 endpoint_id, esp_err_to_name(err));
    }
}

extern "C" void matter_update_illuminance(float lux)
{
    for (int i = 0; i < s_num_slots; i++) {
        if (s_slot_types[i] == SLOT_TYPE_ILLUMINANCE)
            matter_update_illuminance_ep(s_slot_endpoints[i], lux);
    }
}

extern "C" void matter_update_occupancy_ep(uint16_t endpoint_id, bool occupied)
{
    if (!endpoint_id) return;
    /* Occupancy is a bitmap8; update via the esp-matter attribute store (locks
     * the stack internally) as the generated Set accessor is gone in 1.5.1. */
    esp_matter_attr_val_t v = esp_matter_bitmap8(occupied ? 1 : 0);
    esp_err_t err = attribute::update(endpoint_id, OccupancySensing::Id,
        OccupancySensing::Attributes::Occupancy::Id, &v);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "occupancy update EP%u failed: %s",
                 endpoint_id, esp_err_to_name(err));
    }
}

extern "C" void matter_update_occupancy(bool occupied)
{
    for (int i = 0; i < s_num_slots; i++) {
        if (s_slot_types[i] == SLOT_TYPE_OCCUPANCY)
            matter_update_occupancy_ep(s_slot_endpoints[i], occupied);
    }
}

extern "C" void matter_update_boolean_state(uint16_t endpoint_id, bool state)
{
    if (!endpoint_id) return;
    /* The BooleanState endpoint is built as a plain ember-stored cluster (see
     * SLOT_TYPE_CONTACT), so the esp-matter attribute store update path works and
     * locks the stack internally. */
    esp_matter_attr_val_t v = esp_matter_bool(state);
    attribute::update(endpoint_id, BooleanState::Id,
                      BooleanState::Attributes::StateValue::Id, &v);
}

extern "C" esp_err_t matter_switch_event(uint16_t endpoint_id, matter_switch_evt_t evt, uint8_t count)
{
    namespace sw = esp_matter::cluster::switch_cluster::event;
    if (!endpoint_id) return ESP_ERR_INVALID_ARG;

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    auto *cl = chip::app::Clusters::Switch::FindClusterOnEndpoint(endpoint_id);
    if (!cl) {
        chip::DeviceLayer::PlatformMgr().UnlockChipStack();
        return ESP_ERR_INVALID_STATE;
    }
    switch (evt) {
    case MATTER_SWITCH_PRESS:
        for (uint8_t i = 1; i <= count; i++) {
            (void)cl->SetCurrentPosition(1);
            sw::send_initial_press(endpoint_id, 1);
            if (i > 1) sw::send_multi_press_ongoing(endpoint_id, 1, i);
            (void)cl->SetCurrentPosition(0);
            sw::send_short_release(endpoint_id, 1);
        }
        sw::send_multi_press_complete(endpoint_id, 1, count);
        break;
    case MATTER_SWITCH_LONG_START:
        (void)cl->SetCurrentPosition(1);
        sw::send_initial_press(endpoint_id, 1);
        sw::send_long_press(endpoint_id, 1);
        break;
    case MATTER_SWITCH_LONG_STOP:
        (void)cl->SetCurrentPosition(0);
        sw::send_long_release(endpoint_id, 1);
        break;
    case MATTER_SWITCH_LATCH:
        (void)cl->SetCurrentPosition(count ? 1 : 0);
        sw::send_switch_latched(endpoint_id, count ? 1 : 0);
        break;
    }
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    return ESP_OK;
}

/* Write the four ElectricalPowerMeasurement attributes on a given endpoint.
 * Matter units: mW / mV / mA / mHz. These attributes are nullable int64.
 * The ElectricalPowerMeasurement cluster is created dynamically (not in the
 * static ZAP config), so no generated Get/Set accessors exist — use the
 * esp-matter attribute store update path (locks the stack internally). */
/* esp-matter release/v1.6.1 serves the ElectricalPowerMeasurement attributes
 * from a cluster delegate; attribute::update() refuses them (managed
 * internally). One delegate per power endpoint holds the last values. */
namespace {
namespace EPM = chip::app::Clusters::ElectricalPowerMeasurement;
using chip::app::DataModel::Nullable;

class PmDelegate : public EPM::Delegate {
public:
    Nullable<int64_t> voltage, current, power, frequency;

    EPM::PowerModeEnum GetPowerMode() override { return EPM::PowerModeEnum::kAc; }
    uint8_t GetNumberOfMeasurementTypes() override { return 0; }

    /* No accuracy, range or harmonics data: empty lists. */
    CHIP_ERROR StartAccuracyRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR GetAccuracyByIndex(uint8_t, EPM::Structs::MeasurementAccuracyStruct::Type &) override { return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED; }
    CHIP_ERROR EndAccuracyRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR StartRangesRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR GetRangeByIndex(uint8_t, EPM::Structs::MeasurementRangeStruct::Type &) override { return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED; }
    CHIP_ERROR EndRangesRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR StartHarmonicCurrentsRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR GetHarmonicCurrentsByIndex(uint8_t, EPM::Structs::HarmonicMeasurementStruct::Type &) override { return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED; }
    CHIP_ERROR EndHarmonicCurrentsRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR StartHarmonicPhasesRead() override { return CHIP_NO_ERROR; }
    CHIP_ERROR GetHarmonicPhasesByIndex(uint8_t, EPM::Structs::HarmonicMeasurementStruct::Type &) override { return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED; }
    CHIP_ERROR EndHarmonicPhasesRead() override { return CHIP_NO_ERROR; }

    Nullable<int64_t> GetVoltage() override { return voltage; }
    Nullable<int64_t> GetActiveCurrent() override { return current; }
    Nullable<int64_t> GetReactiveCurrent() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetApparentCurrent() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetActivePower() override { return power; }
    Nullable<int64_t> GetReactivePower() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetApparentPower() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetRMSVoltage() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetRMSCurrent() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetRMSPower() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetFrequency() override { return frequency; }
    Nullable<int64_t> GetPowerFactor() override { return Nullable<int64_t>(); }
    Nullable<int64_t> GetNeutralCurrent() override { return Nullable<int64_t>(); }
};

#define PM_DELEGATES_MAX 12   /* 4 hardware channels + 8 Lua slots */
struct { uint16_t ep; PmDelegate *d; } s_pm_delegates[PM_DELEGATES_MAX];

PmDelegate *pm_delegate_for(uint16_t ep)
{
    for (auto &e : s_pm_delegates) if (e.d && e.ep == ep) return e.d;
    return nullptr;
}

void pm_delegate_register(uint16_t ep, PmDelegate *d)
{
    for (auto &e : s_pm_delegates) if (!e.d) { e.ep = ep; e.d = d; return; }
}

/* Store a reading (mW / mV / mA / mHz) and report it when it moved by at least
 * min_delta, so meter noise does not become Thread traffic every 2 s. */
void pm_set(uint16_t ep, Nullable<int64_t> &slot, chip::AttributeId attr, float value, float scale, int64_t min_delta)
{
    if (std::isnan(value)) return;   /* NaN = leave unchanged (Lua may report power only) */
    int64_t v = (int64_t)(value * scale);
    if (!slot.IsNull()) {
        int64_t d = v - slot.Value();
        if (d < 0) d = -d;
        if (d < min_delta) return;
    }
    slot.SetNonNull(v);
    MatterReportingAttributeChangeCallback(ep, EPM::Id, attr);
}
} /* namespace */

static void write_power_attrs(uint16_t ep, float voltage_v, float current_a,
                              float power_w, float frequency_hz)
{
    if (!ep) return;
    PmDelegate *d = pm_delegate_for(ep);
    if (!d) return;
    lock::ScopedChipStackLock lk(portMAX_DELAY);
    pm_set(ep, d->power,     EPM::Attributes::ActivePower::Id,   power_w,      1000.0f, 500);
    pm_set(ep, d->voltage,   EPM::Attributes::Voltage::Id,       voltage_v,    1000.0f, 500);
    pm_set(ep, d->current,   EPM::Attributes::ActiveCurrent::Id, current_a,    1000.0f, 10);
    pm_set(ep, d->frequency, EPM::Attributes::Frequency::Id,     frequency_hz, 1000.0f, 100);
}

extern "C" void matter_update_power_ch(int ch, float voltage_v, float current_a,
                                       float power_w, float frequency_hz)
{
    if (ch < 0 || ch >= (int)(sizeof(s_pm_endpoint) / sizeof(s_pm_endpoint[0])) || !s_pm_endpoint[ch]) return;
    write_power_attrs(s_pm_endpoint[ch], voltage_v, current_a, power_w, frequency_hz);
}

extern "C" void matter_update_power_ep(uint16_t endpoint_id, float voltage_v, float current_a,
                                       float power_w, float frequency_hz)
{
    /* Lua-driven SLOT_TYPE_POWER endpoint: write straight to the slot's own EP. */
    write_power_attrs(endpoint_id, voltage_v, current_a, power_w, frequency_hz);
}

extern "C" void matter_update_power(float voltage_v, float current_a,
                                    float power_w, float frequency_hz)
{
    matter_update_power_ch(0, voltage_v, current_a, power_w, frequency_hz);
}

/* Relay channel (0-based) a slot controls, -1 when it is not a relay slot. */
static int relay_slot_channel(int slot)
{
    return s_slot_types[slot] == SLOT_TYPE_RELAY ? s_slot_channels[slot] : -1;
}

extern "C" void matter_update_relay_onoff(int ch, bool on)
{
    esp_matter_attr_val_t v = esp_matter_bool(on);
    for (int i = 0; i < s_num_slots; i++) {
        if (relay_slot_channel(i) == ch && s_slot_endpoints[i]) {
            attribute::update(s_slot_endpoints[i],
                OnOff::Id,
                OnOff::Attributes::OnOff::Id, &v);
        }
    }
}

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
/* Thread connectivity watchdog. OpenThread normally re-attaches on its own, but
 * on ESP32-C6 + Matter a node can occasionally stay DETACHED after a partition/
 * leader change or a radio-coex hiccup, becoming unreachable over Thread (HA
 * cannot drive the relay, bindings do not emit) until a manual reboot. This
 * watchdog watches the attach state and recovers automatically:
 *   - soft: toggle the Thread interface to force a fresh attach,
 *   - hard: reboot if still detached after a longer period. */
#define TWDG_PERIOD_US   (30ULL * 1000 * 1000)   /* check every 30 s */
#define TWDG_SOFT_TICKS  4                        /* ~2 min detached → toggle */
#define TWDG_HARD_TICKS  10                       /* ~5 min detached → reboot */

static esp_timer_handle_t s_twdg_timer = nullptr;
static int                s_twdg_detached_ticks = 0;

static void thread_watchdog_toggle(void)
{
    CHIP_ERROR err = chip::DeviceLayer::ThreadStackMgr().SetThreadEnabled(false);
    if (err == CHIP_NO_ERROR) {
        err = chip::DeviceLayer::ThreadStackMgr().SetThreadEnabled(true);
    }
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Thread interface toggle failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

static void thread_watchdog_cb(void *)
{
    auto &conn = chip::DeviceLayer::ConnectivityMgr();
    if (!conn.IsThreadProvisioned() || !conn.IsThreadEnabled()) {
        s_twdg_detached_ticks = 0;   /* not on Thread / intentionally off */
        return;
    }
    if (conn.IsThreadAttached()) {
        if (s_twdg_detached_ticks)
            ESP_LOGI(TAG, "Thread re-attached — watchdog reset");
        s_twdg_detached_ticks = 0;
        return;
    }

    /* The SoftAP fallback may hold Thread down on purpose to give the AP its
     * airtime; that is not a fault and the window restores it itself. */
    if (wifi_coex_thread_parked()) {
        s_twdg_detached_ticks = 0;
        return;
    }

    /* A detached node while WiFi is on is not necessarily a fault: giving up
     * the router role and rx-on-when-idle makes the node re-attach as a sleepy
     * child, and on a shared radio that takes longer than one tick. Toggling
     * the interface under an active coex session only adds MLE traffic to the
     * radio both stacks fight over, and a reboot would kill the WiFi window
     * the user asked for — so the watchdog just waits for WiFi to go off. */
    if (wifi_coex_active()) {
        s_twdg_detached_ticks = 0;
        ESP_LOGI(TAG, "Thread detached while WiFi is on — watchdog waits "
                      "for WiFi to go off");
        return;
    }

    s_twdg_detached_ticks++;
    ESP_LOGW(TAG, "Thread detached — watchdog tick %d", s_twdg_detached_ticks);

    if (s_twdg_detached_ticks == TWDG_SOFT_TICKS) {
        ESP_LOGW(TAG, "Thread detached ~%d s — toggling interface to force re-attach",
                 (int)(TWDG_SOFT_TICKS * 30));
        thread_watchdog_toggle();
    } else if (s_twdg_detached_ticks >= TWDG_HARD_TICKS) {
        ESP_LOGE(TAG, "Thread still detached ~%d s — rebooting to recover",
                 (int)(TWDG_HARD_TICKS * 30));
        esp_restart();
    }
}
#endif

extern "C" void matter_thread_watchdog_start(void)
{
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    if (s_twdg_timer) return;
    const esp_timer_create_args_t args = {
        .callback = &thread_watchdog_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "thread_wdg",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_twdg_timer) != ESP_OK) {
        ESP_LOGE(TAG, "Thread watchdog: timer create failed");
        return;
    }
    esp_timer_start_periodic(s_twdg_timer, TWDG_PERIOD_US);
    ESP_LOGI(TAG, "Thread connectivity watchdog started (soft ~2 min, hard ~5 min)");
#endif
}

#if OPENTHREAD_CONFIG_SRP_SERVER_ENABLE
/* Fallback SRP server: only fills the void when no real Thread Border Router
 * is present. A BR (e.g. Google Nest) runs the authoritative SRP server AND an
 * advertising proxy that bridges registrations to the LAN mDNS — without which
 * an off-mesh controller (matter.js/HA) cannot discover any Matter device.
 * Our node has no advertising proxy, so if it wins the SRP anycast election it
 * silently hides the whole mesh from the controller. We therefore run the SRP
 * server only as a fallback and yield the moment a border router appears.
 *
 * Detection of a border router keys on external routes / on-mesh prefixes in
 * the Thread Network Data — things a BR publishes (OMR prefix, on-link/default
 * routes) but a plain SRP-server node does not. Detection is deliberately
 * biased toward "BR present" (yield) — the dangerous failure is falsely
 * enabling and hijacking mesh-wide discovery.
 *
 * When no BR is present, multiple fallback nodes elect a SINGLE active server
 * so they don't all enable at once and keep toggling each other:
 *   - Each node reads the DNS/SRP server entries other nodes advertise in the
 *     Thread Network Data. The node with the LOWEST RLOC16 wins; higher-RLOC
 *     nodes yield (debounced, so a brief netdata hiccup doesn't cause flapping).
 *   - Enabling is delayed by a base debounce PLUS a per-node RANDOM jitter, so
 *     two nodes rarely activate in the same instant during the initial gap.
 * The RLOC ordering is a stable total order, so convergence is deterministic
 * (lowest RLOC stays on) regardless of who happened to start first. */
#define SRP_EVAL_PERIOD_US        (5 * 1000 * 1000)  /* re-evaluate every 5 s */
#define SRP_NO_BR_DEBOUNCE_TICKS  6                  /* ~30 s base delay w/o BR */
#define SRP_JITTER_TICKS          6                  /* +0..30 s random stagger */
#define SRP_YIELD_DEBOUNCE_TICKS  3                  /* ~15 s before yielding to peer */
#define THREAD_ENTERPRISE_NUMBER  44970u             /* DNS/SRP service enterprise no. */

static bool             s_srp_server_enabled = false;
static bool             s_srp_fallback_active = false;
static bool             s_srp_fallback_paused = false;
static esp_timer_handle_t s_srp_eval_timer = nullptr;
static int              s_srp_no_br_ticks = 0;
static int              s_srp_yield_ticks = 0;
static int              s_srp_enable_target = SRP_NO_BR_DEBOUNCE_TICKS;

static void srp_pick_enable_target(void)
{
    s_srp_enable_target = SRP_NO_BR_DEBOUNCE_TICKS +
                          (int)(esp_random() % (SRP_JITTER_TICKS + 1));
}

/* Must be called with the Thread stack lock held. */
static bool other_border_router_present(otInstance *instance)
{
    uint16_t self_rloc = otThreadGetRloc16(instance);

    otNetworkDataIterator it = OT_NETWORK_DATA_ITERATOR_INIT;
    otExternalRouteConfig route;
    while (otNetDataGetNextRoute(instance, &it, &route) == OT_ERROR_NONE) {
        if (route.mRloc16 != self_rloc)
            return true;
    }

    it = OT_NETWORK_DATA_ITERATOR_INIT;
    otBorderRouterConfig prefix;
    while (otNetDataGetNextOnMeshPrefix(instance, &it, &prefix) == OT_ERROR_NONE) {
        if (prefix.mRloc16 != self_rloc)
            return true;
    }
    return false;
}

/* Must be called with the Thread stack lock held. Returns the lowest RLOC16 of
 * any OTHER DNS/SRP server advertised in the Thread Network Data, or 0xFFFF if
 * none. DNS/SRP service = Thread enterprise number 44970, service-data byte 0
 * of 0x5c (anycast) or 0x5d (unicast). */
static uint16_t lowest_other_srp_server_rloc(otInstance *instance)
{
    uint16_t self = otThreadGetRloc16(instance);
    uint16_t best = 0xFFFF;

    otNetworkDataIterator it = OT_NETWORK_DATA_ITERATOR_INIT;
    otServiceConfig svc;
    while (otNetDataGetNextService(instance, &it, &svc) == OT_ERROR_NONE) {
        if (svc.mEnterpriseNumber != THREAD_ENTERPRISE_NUMBER) continue;
        if (svc.mServiceDataLength < 1) continue;
        uint8_t sn = svc.mServiceData[0];
        if (sn != 0x5c && sn != 0x5d) continue;
        uint16_t rloc = svc.mServerConfig.mRloc16;
        if (rloc == self) continue;
        if (rloc < best) best = rloc;
    }
    return best;
}

/* Must be called with the Thread stack lock held. */
static void srp_set_enabled_locked(otInstance *instance, bool enable)
{
    if (enable == s_srp_server_enabled) return;
    otSrpServerSetEnabled(instance, enable);
    s_srp_server_enabled = enable;
    ESP_LOGW(TAG, "SRP fallback server %s", enable
             ? "ENABLED (no border router — elected as lowest RLOC)"
             : "DISABLED (border router present or lower-RLOC peer — yielding)");
}

static void srp_eval_cb(void *)
{
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance) {
        otDeviceRole role = otThreadGetDeviceRole(instance);
        bool eligible = (role == OT_DEVICE_ROLE_ROUTER || role == OT_DEVICE_ROLE_LEADER);

        if (other_border_router_present(instance)) {
            /* Real border router present → always yield immediately. */
            s_srp_no_br_ticks = 0;
            s_srp_yield_ticks = 0;
            srp_pick_enable_target();                  /* fresh delay for next gap */
            srp_set_enabled_locked(instance, false);
        } else {
            uint16_t self  = otThreadGetRloc16(instance);
            uint16_t other = lowest_other_srp_server_rloc(instance);
            bool peer_wins = (other != 0xFFFF && other < self);

            if (peer_wins) {
                /* A lower-RLOC fallback server should be the single active one. */
                s_srp_no_br_ticks = 0;
                if (s_srp_server_enabled) {
                    if (++s_srp_yield_ticks >= SRP_YIELD_DEBOUNCE_TICKS) {
                        srp_set_enabled_locked(instance, false);
                        s_srp_yield_ticks = 0;
                    }
                }
            } else {
                /* We are the lowest-RLOC candidate (or the only one). */
                s_srp_yield_ticks = 0;
                if (s_srp_no_br_ticks < s_srp_enable_target) s_srp_no_br_ticks++;
                if (eligible && s_srp_no_br_ticks >= s_srp_enable_target)
                    srp_set_enabled_locked(instance, true);
            }
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
}
#endif

extern "C" esp_err_t matter_srp_server_start(void)
{
#if OPENTHREAD_CONFIG_SRP_SERVER_ENABLE
    if (s_srp_fallback_active) return ESP_OK;

    srp_pick_enable_target();   /* per-node random enable delay to stagger peers */

    const esp_timer_create_args_t args = {
        .callback = &srp_eval_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "srp_eval",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&args, &s_srp_eval_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SRP fallback: timer create failed (%s)", esp_err_to_name(err));
        return err;
    }
    esp_timer_start_periodic(s_srp_eval_timer, SRP_EVAL_PERIOD_US);
    s_srp_fallback_active = true;
    ESP_LOGI(TAG, "SRP fallback controller started — yields to any Thread border router");
    return ESP_OK;
#else
    ESP_LOGW(TAG, "SRP server not compiled in (OPENTHREAD_CONFIG_SRP_SERVER_ENABLE=0)");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

extern "C" esp_err_t matter_srp_fallback_pause(bool pause)
{
#if OPENTHREAD_CONFIG_SRP_SERVER_ENABLE
    if (!s_srp_fallback_active || s_srp_eval_timer == nullptr) return ESP_OK;
    if (pause == s_srp_fallback_paused) return ESP_OK;
    s_srp_fallback_paused = pause;

    if (pause) {
        esp_timer_stop(s_srp_eval_timer);
        chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
        otInstance *instance = esp_openthread_get_instance();
        if (instance) srp_set_enabled_locked(instance, false);
        chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
        s_srp_no_br_ticks = 0;
        s_srp_yield_ticks = 0;
        srp_pick_enable_target();
        ESP_LOGW(TAG, "SRP fallback paused");
        return ESP_OK;
    }

    esp_err_t err = esp_timer_start_periodic(s_srp_eval_timer, SRP_EVAL_PERIOD_US);
    if (err != ESP_OK) {
        s_srp_fallback_paused = true;   /* stay paused so a retry can resume */
        ESP_LOGE(TAG, "SRP fallback: resume failed (%s)", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "SRP fallback resumed — re-running the election");
    return ESP_OK;
#else
    (void)pause;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

extern "C" esp_err_t matter_thread_router_eligible_set(bool eligible)
{
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    esp_err_t ret = ESP_OK;
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance == nullptr) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        otError err = otThreadSetRouterEligible(instance, eligible);
        if (err != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "otThreadSetRouterEligible(%d) failed: %d", eligible, err);
            ret = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "Thread router eligibility -> %s (role now %d)",
                     eligible ? "enabled" : "disabled",
                     (int)otThreadGetDeviceRole(instance));
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
    return ret;
#else
    (void)eligible;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

extern "C" esp_err_t matter_thread_sleepy_set(bool sleepy, uint32_t poll_period_ms)
{
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    esp_err_t ret = ESP_OK;
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance == nullptr) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        otLinkModeConfig mode = otThreadGetLinkMode(instance);
        mode.mRxOnWhenIdle = !sleepy;
        /* OpenThread rejects rx-off-when-idle on a full Thread device with
         * OT_ERROR_INVALID_ARGS, so a sleepy node must give up the FTD role in
         * the same link mode. Full network data stays requested: without it the
         * node loses the on-mesh prefix routes and off-mesh sends fail with
         * lwIP ERR_RTE, which cuts Matter off from the controller. */
        mode.mDeviceType   = !sleepy;
        mode.mNetworkData  = true;
        otError err = otThreadSetLinkMode(instance, mode);
        if (err == OT_ERROR_NONE && sleepy)
            err = otLinkSetPollPeriod(instance, poll_period_ms);
        if (err != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "Thread sleepy(%d) failed: %d", sleepy, err);
            ret = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "Thread rx-on-when-idle -> %s (role now %d)",
                     sleepy ? "off, polling parent" : "on",
                     (int)otThreadGetDeviceRole(instance));
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
    return ret;
#else
    (void)sleepy; (void)poll_period_ms;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

extern "C" esp_err_t matter_thread_enabled_set(bool enabled)
{
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    CHIP_ERROR err = chip::DeviceLayer::ThreadStackMgr().SetThreadEnabled(enabled);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Thread interface %s failed: %" CHIP_ERROR_FORMAT,
                 enabled ? "up" : "down", err.Format());
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "Thread interface -> %s", enabled ? "up" : "down");
    return ESP_OK;
#else
    (void)enabled;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

extern "C" bool matter_thread_is_enabled(void)
{
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    return chip::DeviceLayer::ConnectivityMgr().IsThreadEnabled();
#else
    return false;
#endif
}

extern "C" bool matter_is_commissioned(void)
{
    chip::DeviceLayer::PlatformMgr().LockChipStack();
    bool commissioned = chip::Server::GetInstance().GetFabricTable().FabricCount() > 0;
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    return commissioned;
}

#if CONFIG_ENABLE_CHIPOBLE
static volatile bool s_ble_released = false;

static void ble_deinit_handler(const chip::DeviceLayer::ChipDeviceEvent *event,
                               intptr_t /*arg*/)
{
    if (event->Type == chip::DeviceLayer::DeviceEventType::kBLEDeinitialized)
        s_ble_released = true;
}
#endif

extern "C" esp_err_t matter_ble_release(uint32_t timeout_ms)
{
#if CONFIG_ENABLE_CHIPOBLE
    size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    chip::DeviceLayer::PlatformMgr().LockChipStack();
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().AddEventHandler(ble_deinit_handler, 0);
    if (err != CHIP_NO_ERROR)
        ESP_LOGE(TAG, "BLE deinit handler not registered: %" CHIP_ERROR_FORMAT, err.Format());
    chip::DeviceLayer::Internal::BLEMgr().Shutdown();
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    for (uint32_t waited = 0; !s_ble_released && waited < timeout_ms; waited += 100)
        vTaskDelay(pdMS_TO_TICKS(100));
    size_t after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    if (!s_ble_released) {
        ESP_LOGE(TAG, "BLE shut down, but its memory was not released within %u ms "
                      "(free heap %u)", (unsigned)timeout_ms, (unsigned)after);
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGW(TAG, "BLE shut down and its memory released (free heap %u -> %u)",
             (unsigned)before, (unsigned)after);
    return ESP_OK;
#else
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/* ------------------------------------------------------------------------- *
 * Thread IPv6 address logger (spike): print the device's Thread unicast
 * addresses so the management page can be reached over IPv6/Thread from a
 * browser. The globally-routable OMR address (SLAAC origin, handed out by a
 * border router) is the one to use from the LAN; link-local (fe80::) and the
 * mesh-local EID are not reachable off-mesh.
 * ------------------------------------------------------------------------- */
#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
static esp_timer_handle_t s_addr_log_timer = nullptr;
static bool s_omr_logged = false;
static char s_srp_http_instance[64] = {0};
static bool s_srp_http_logged = false;
/* Set once the host has been deregistered on the way to a reset, so nothing
 * re-registers it in the seconds before the reboot. */
static volatile bool s_srp_shutdown = false;

static const char *addr_origin_str(uint8_t origin)
{
    switch (origin) {
    case OT_ADDRESS_ORIGIN_THREAD: return "thread";
    case OT_ADDRESS_ORIGIN_SLAAC:  return "slaac";
    case OT_ADDRESS_ORIGIN_DHCPV6: return "dhcp6";
    case OT_ADDRESS_ORIGIN_MANUAL: return "manual";
    default:                       return "?";
    }
}

extern "C" void matter_log_thread_addrs(void)
{
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance) {
        const otMeshLocalPrefix *ml = otThreadGetMeshLocalPrefix(instance);
        ESP_LOGW(TAG, "---- Thread IPv6 addresses (role=%d) ----",
                 (int)otThreadGetDeviceRole(instance));
        for (const otNetifAddress *a = otIp6GetUnicastAddresses(instance);
             a != nullptr; a = a->mNext) {
            char buf[OT_IP6_ADDRESS_STRING_SIZE];
            otIp6AddressToString(&a->mAddress, buf, sizeof(buf));

            const uint8_t *b = a->mAddress.mFields.m8;
            bool link_local = (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
            bool mesh_local = (ml && memcmp(b, ml->m8, 8) == 0);
            const char *hint = "";
            if (link_local)      hint = " (link-local, not routable off-mesh)";
            else if (mesh_local) hint = " (mesh-local, not routable off-mesh)";
            else if (a->mAddressOrigin == OT_ADDRESS_ORIGIN_SLAAC)
                hint = " <-- OMR, try http://[this]/ from the LAN";

            ESP_LOGW(TAG, "  %s/%u origin=%s%s",
                     buf, a->mPrefixLength, addr_origin_str(a->mAddressOrigin), hint);
        }
        ESP_LOGW(TAG, "-----------------------------------------");
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
}

/* True once the device owns a globally-routable OMR address (SLAAC origin),
 * i.e. a border router has handed out a prefix. Used to stop the one-shot
 * address logging once it has something useful to show. */
static bool thread_has_omr(void)
{
    bool found = false;
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance) {
        const otMeshLocalPrefix *ml = otThreadGetMeshLocalPrefix(instance);
        for (const otNetifAddress *a = otIp6GetUnicastAddresses(instance);
             a != nullptr; a = a->mNext) {
            const uint8_t *b = a->mAddress.mFields.m8;
            bool link_local = (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
            bool mesh_local = (ml && memcmp(b, ml->m8, 8) == 0);
            if (!link_local && !mesh_local &&
                a->mAddressOrigin == OT_ADDRESS_ORIGIN_SLAAC) {
                found = true;
                break;
            }
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();
    return found;
}

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD_SRP_CLIENT
/* Runs on the Matter/CHIP task (via ScheduleWork) so it can never interleave
 * with CHIP's own SRP advertise cycle. ThreadStackMgr().AddSrpService() is the
 * same managed entry point CHIP uses for its operational service: it adds to
 * CHIP's SRP service array (deduped by instance+type, so no "RRset duplicated"
 * collision) and attaches to the SRP host CHIP already registered. CHIP's
 * advertise cycle marks all services invalid and removes the ones it did not
 * re-add, so this must be re-invoked periodically to keep _http._tcp alive; a
 * re-add of an unchanged service is a cheap no-op (just clears the invalid
 * flag, no SRP traffic). */
static void srp_add_http_service(intptr_t /*arg*/)
{
    if (s_srp_shutdown) return;

    if (s_srp_http_instance[0] == '\0') {
        snprintf(s_srp_http_instance, sizeof(s_srp_http_instance), "%s", settings_hostname_get());
    }

    chip::Span<const char * const> noSubTypes;
    chip::Span<const chip::Dnssd::TextEntry> noTxtEntries;
    CHIP_ERROR err = chip::DeviceLayer::ThreadStackMgr().AddSrpService(
        s_srp_http_instance, "_http._tcp", 80, noSubTypes, noTxtEntries);
    if (err == CHIP_NO_ERROR) {
        if (!s_srp_http_logged) {
            ESP_LOGW(TAG, "SRP: advertising _http._tcp '%s' (port 80) via CHIP SRP client "
                          "-- discover with 'dns-sd -B _http._tcp' / avahi-browse; a border "
                          "router advertising proxy publishes it as LAN mDNS",
                     s_srp_http_instance);
            s_srp_http_logged = true;
        }
    }
    /* On error the SRP host is not set up yet (Thread not attached) -- the next
     * timer tick retries. */
}

extern "C" void matter_srp_advertise_httpd(void)
{
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(srp_add_http_service, 0);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGW(TAG, "SRP: ScheduleWork failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

/* Hand the SRP host name back to the server before a reset wipes the client's
 * ECDSA key. Without this the server keeps the old registration under its key
 * lease (14 days by default), and the freshly reset device -- same host name,
 * new key -- gets "domain name or RRset is duplicated" until that lease runs
 * out or the border router restarts. Blocks until the server confirms, because
 * the caller reboots right after. */
extern "C" esp_err_t matter_srp_deregister(uint32_t timeout_ms)
{
    s_srp_shutdown = true;

    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    otError err = instance ? otSrpClientRemoveHostAndServices(instance, true, true)
                           : OT_ERROR_INVALID_STATE;
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

    if (err == OT_ERROR_ALREADY) return ESP_OK;      /* nothing registered */
    if (err != OT_ERROR_NONE) {
        ESP_LOGW(TAG, "SRP: deregister could not start (%d)", (int)err);
        return ESP_FAIL;
    }

    const uint32_t step_ms = 100;
    for (uint32_t waited = 0; waited < timeout_ms; waited += step_ms) {
        vTaskDelay(pdMS_TO_TICKS(step_ms));

        otSrpClientItemState state = OT_SRP_CLIENT_ITEM_STATE_REMOVING;
        chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
        instance = esp_openthread_get_instance();
        if (instance) {
            const otSrpClientHostInfo *host = otSrpClientGetHostInfo(instance);
            if (host) state = host->mState;
        }
        chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

        if (state == OT_SRP_CLIENT_ITEM_STATE_REMOVED) {
            ESP_LOGW(TAG, "SRP: host '%s' and its services deregistered, key lease released",
                     s_srp_http_instance);
            return ESP_OK;
        }
    }

    ESP_LOGW(TAG, "SRP: server did not confirm the removal within %" PRIu32 " ms -- "
                  "it may report a duplicated name until its key lease expires",
             timeout_ms);
    return ESP_ERR_TIMEOUT;
}
#else
extern "C" void matter_srp_advertise_httpd(void) {}
extern "C" esp_err_t matter_srp_deregister(uint32_t) { return ESP_ERR_NOT_SUPPORTED; }
#endif

/* OpenThread keeps the SRP client's ECDSA key in PSA storage since ESP-IDF 6
 * (OPENTHREAD_CONFIG_PSA_ITS_NVM_OFFSET + KeyRefManager::kEcdsa). If that key
 * cannot sign, every SRP update fails locally, CHIP's DNS-SD never initializes
 * and both advertising and peer lookups fail with CHIP_ERROR_INCORRECT_STATE.
 * Log what PSA does with it, and destroy an unusable key so OpenThread
 * generates a fresh one on its next SRP update. */
static constexpr psa_key_id_t kOtSrpKeyId = 0x20007;

static void srp_key_test_scratch(bool persistent, psa_algorithm_t alg, const char *label,
                                 const uint8_t *hash)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&a, alg);
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    if (persistent) {
        psa_set_key_lifetime(&a, PSA_KEY_LIFETIME_PERSISTENT);
        psa_set_key_id(&a, 0x2F0F0);
    }
    psa_key_id_t id = 0;
    psa_status_t gen = psa_generate_key(&a, &id);
    psa_status_t sg  = PSA_ERROR_BAD_STATE;
    if (gen == PSA_SUCCESS) {
        uint8_t sig[64];
        size_t len = 0;
        sg = psa_sign_hash(id, alg, hash, 32, sig, sizeof(sig), &len);
        psa_destroy_key(id);
    }
    psa_reset_key_attributes(&a);
    ESP_LOGW(TAG, "SRP key test: scratch %s: generate=%d sign=%d", label, (int)gen, (int)sg);
}

static void srp_key_selftest(void)
{
    static bool done = false;
    if (done) return;
    done = true;

    uint8_t hash[32];
    size_t len = 0;
    psa_status_t st = psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)"srp", 3, hash, sizeof(hash), &len);
    ESP_LOGW(TAG, "SRP key test: sha256=%d", (int)st);
    if (st != PSA_SUCCESS) memset(hash, 0x5a, sizeof(hash));

    const psa_algorithm_t det = PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_SHA_256);
    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_status_t ga = psa_get_key_attributes(kOtSrpKeyId, &attr);
    if (ga == PSA_SUCCESS) {
        uint8_t pub[65];
        uint8_t sig[64];
        psa_status_t ex = psa_export_public_key(kOtSrpKeyId, pub, sizeof(pub), &len);
        psa_status_t sg = psa_sign_hash(kOtSrpKeyId, det, hash, sizeof(hash), sig, sizeof(sig), &len);
        ESP_LOGW(TAG, "SRP key test: OT key 0x%" PRIx32 " type=0x%x bits=%u alg=0x%" PRIx32
                      " usage=0x%" PRIx32 " lifetime=0x%" PRIx32 " export=%d sign=%d",
                 (uint32_t)kOtSrpKeyId, (unsigned)psa_get_key_type(&attr), (unsigned)psa_get_key_bits(&attr),
                 (uint32_t)psa_get_key_algorithm(&attr), (uint32_t)psa_get_key_usage_flags(&attr),
                 (uint32_t)psa_get_key_lifetime(&attr), (int)ex, (int)sg);
        if (ex != PSA_SUCCESS || sg != PSA_SUCCESS) {
            psa_status_t ds = psa_destroy_key(kOtSrpKeyId);
            ESP_LOGW(TAG, "SRP key test: OT key unusable, destroyed (%d) -- OpenThread generates a new one", (int)ds);
        }
    } else {
        ESP_LOGW(TAG, "SRP key test: no OT key 0x%" PRIx32 " in PSA storage (%d)", (uint32_t)kOtSrpKeyId, (int)ga);
    }
    psa_reset_key_attributes(&attr);
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

    srp_key_test_scratch(false, det, "volatile det-ECDSA", hash);
    srp_key_test_scratch(false, PSA_ALG_ECDSA(PSA_ALG_SHA_256), "volatile ECDSA", hash);
    srp_key_test_scratch(true, det, "persistent det-ECDSA", hash);
}

extern "C" void matter_thread_addr_log_start(void)
{
    srp_key_selftest();
    if (s_addr_log_timer) return;
    const esp_timer_create_args_t args = {
        .callback = [](void *) {
            /* Log the IPv6 addresses until an OMR address shows up, then go
             * quiet -- one useful dump instead of every 15 s forever. */
            if (!s_omr_logged) {
                matter_log_thread_addrs();
                if (thread_has_omr()) s_omr_logged = true;
            }
            /* Keep (re-)publishing _http._tcp so it survives CHIP's advertise
             * cycles; cheap no-op once registered. */
            matter_srp_advertise_httpd();
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "addr_log",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_addr_log_timer) == ESP_OK) {
        esp_timer_start_periodic(s_addr_log_timer, 15 * 1000 * 1000);  /* 15 s */
        ESP_LOGI(TAG, "Thread IPv6 address logger started");
    }
    matter_log_thread_addrs();     /* also log immediately */
    matter_srp_advertise_httpd();  /* register _http._tcp once the SRP host exists */
}
#else
extern "C" void matter_log_thread_addrs(void) {}
extern "C" void matter_thread_addr_log_start(void) {}
extern "C" void matter_srp_advertise_httpd(void) {}
extern "C" esp_err_t matter_srp_deregister(uint32_t) { return ESP_ERR_NOT_SUPPORTED; }
#endif

extern "C" void matter_factory_reset(void)
{
    ESP_LOGW(TAG, "factory reset requested");
    esp_matter::factory_reset();   /* wipes Matter NVS + reboot */
}

/* Commission mode: delete every commissioned fabric through the CHIP FabricTable
 * API. This removes the NOCs, operational keys and index metadata regardless of
 * which NVS namespace/partition they live in — unlike erasing the "chip-kvs"
 * namespace directly, which misses fabric data on devices whose KVS lives in a
 * separate partition. Scripts and WiFi config (in the "settings" namespace) are kept.
 * After this the device boots uncommissioned → BLE commissioning advertising. */
extern "C" void matter_delete_all_fabrics(void)
{
    chip::DeviceLayer::PlatformMgr().LockChipStack();
    auto &fabricTable = chip::Server::GetInstance().GetFabricTable();

    /* Collect indices first — deleting while iterating invalidates the iterator. */
    chip::FabricIndex indices[CHIP_CONFIG_MAX_FABRICS];
    size_t count = 0;
    for (const auto &fb : fabricTable) {
        if (count < CHIP_CONFIG_MAX_FABRICS) {
            indices[count++] = fb.GetFabricIndex();
        }
    }
    for (size_t i = 0; i < count; i++) {
        CHIP_ERROR err = fabricTable.Delete(indices[i]);
        ESP_LOGW(TAG, "Deleted fabric index %u: %s", indices[i], chip::ErrorStr(err));
    }
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    ESP_LOGW(TAG, "matter_delete_all_fabrics: removed %u fabric(s)", (unsigned)count);
}

extern "C" int matter_fabric_dump(char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0) return 0;
    size_t off = 0;
    int count = 0;

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    for (const auto &fb : chip::Server::GetInstance().GetFabricTable()) {
        count++;
        chip::PeerId peer = fb.GetPeerId();
        chip::CharSpan label = fb.GetFabricLabel();
        int n = snprintf(buf + off, buf_len - off,
            "%s[%u] compressed_fabric=%016llX node=0x%llX vendor=0x%04X label=\"%.*s\"",
            (off > 0 ? "\n" : ""), (unsigned) fb.GetFabricIndex(),
            (unsigned long long) peer.GetCompressedFabricId(),
            (unsigned long long) peer.GetNodeId(), (unsigned) fb.GetVendorId(),
            (int) label.size(), label.data() ? label.data() : "");
        if (n < 0 || (size_t) n >= buf_len - off) { off = buf_len - 1; break; }
        off += n;
    }
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();

    buf[off] = '\0';
    return count;
}

extern "C" int matter_binding_dump(char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0) return 0;
    size_t off = 0;
    int count = 0;

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    for (const auto &e : Binding::Table::GetInstance()) {
        count++;
        int n = snprintf(buf + off, buf_len - off,
            "%s[%d] type=%u local_ep=%u remote_ep=%u node=0x%llx group=%u cluster=0x%lx fabric=%u",
            (off > 0 ? "\n" : ""), count,
            (unsigned) e.type, e.local, e.remote,
            (unsigned long long) e.nodeId, (unsigned) e.groupId,
            (unsigned long) e.clusterId.value_or(0), (unsigned) e.fabricIndex);
        if (n < 0 || (size_t) n >= buf_len - off) { off = buf_len - 1; break; }
        off += n;
    }
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();

    buf[off] = '\0';
    return count;
}

extern "C" uint16_t matter_get_slot_endpoint(uint8_t slot)
{
    if (slot >= s_num_slots) return 0;
    return s_slot_endpoints[slot];
}


/* ---------------- Endpoint setup ---------------- */

static esp_err_t identify_cb(identification::callback_type_t /*type*/, uint16_t endpoint_id,
                             uint8_t /*effect_id*/, uint8_t /*effect_variant*/, void * /*priv*/)
{
    ESP_LOGI(TAG, "Identify on ep=%u", endpoint_id);
    return ESP_OK;
}

static esp_err_t attribute_update_cb(attribute::callback_type_t type, uint16_t endpoint_id,
                                     uint32_t cluster_id, uint32_t attribute_id,
                                     esp_matter_attr_val_t *val, void * /*priv*/)
{
    if (type != PRE_UPDATE) return ESP_OK;
    if (cluster_id != OnOff::Id || attribute_id != OnOff::Attributes::OnOff::Id)
        return ESP_OK;

    /* Check if this endpoint is a relay slot */
    for (int i = 0; i < s_num_slots; i++) {
        if (s_slot_endpoints[i] != endpoint_id) continue;
        int ch = relay_slot_channel(i);
        if (ch >= 0) {
            relay_set_ch(ch, val->val.b);
            ESP_LOGI(TAG, "EP%u OnOff -> relay ch%d %s", endpoint_id, ch,
                     val->val.b ? "ON" : "OFF");
            break;
        }
    }
    return ESP_OK;
}

/* BindingManager: esp_matter v1.5 defers initialization until kDnssdInitialized.
 * Without a border router / SRP server, DNS-SD never becomes ready and the
 * binding table is never loaded from persistent storage.  We force-init here
 * so bindings work even without network connectivity. */
static void force_binding_manager_init(intptr_t)
{
    esp_matter::client::binding_manager_init();
    ESP_LOGI(TAG, "BindingManager force-initialized (table loaded from NVS)");
}

/* esp-matter release/v1.6.1: an Electrical Sensor needs at least one measurement
 * cluster enabled, the power measurement cluster needs AC or DC, and Power
 * Topology needs exactly one topology feature. */
static PmDelegate *pm_sensor_config(endpoint::electrical_sensor::config_t &cfg)
{
    PmDelegate *d = new PmDelegate();
    cluster::electrical_power_measurement::config_t &epm = cfg.with_electrical_power_measurement();
    epm.feature_flags = cluster::electrical_power_measurement::feature::alternating_current::get_id();
    epm.delegate = d;
    cfg.power_topology.feature_flags =
        cluster::power_topology::feature::node_topology::get_id();
    return d;
}

static endpoint_t *create_endpoint_for_type(node_t *node, script_slot_type_t type, int channel)
{
    switch (type) {
    case SLOT_TYPE_ONOFF_TOGGLE: {
        /* OnOff Light Switch + LevelControl + ColorControl + Binding */
        on_off_light_switch::config_t cfg;
        endpoint_t *ep = on_off_light_switch::create(node, &cfg, ENDPOINT_FLAG_NONE, NULL);
        level_control::config_t lvl_cfg;
        level_control::create(ep, &lvl_cfg, CLUSTER_FLAG_CLIENT);
        color_control::config_t cc_cfg;
        color_control::create(ep, &cc_cfg, CLUSTER_FLAG_CLIENT);
        binding::config_t bind_cfg;
        binding::create(ep, &bind_cfg, CLUSTER_FLAG_SERVER);
        return ep;
    }
    case SLOT_TYPE_ONOFF_STATE: {
        /* OnOff Light Switch + Binding (state-follow) */
        on_off_light_switch::config_t cfg;
        endpoint_t *ep = on_off_light_switch::create(node, &cfg, ENDPOINT_FLAG_NONE, NULL);
        binding::config_t bind_cfg;
        binding::create(ep, &bind_cfg, CLUSTER_FLAG_SERVER);
        return ep;
    }
    case SLOT_TYPE_TEMPERATURE: {
        /* Build the Temperature Sensor as a plain ember-stored cluster (same as
         * the Contact Sensor). The temperature_sensor::create() helper registers
         * MeasuredValue with external/managed storage, so attribute::update()
         * never writes it and the value stays null in the data model. Creating
         * the cluster generically keeps MeasuredValue writable via the esp-matter
         * attribute store. MeasuredValue/Min/Max are nullable int16. */
        endpoint_t *ep = esp_matter::endpoint::create(node, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) return NULL;
        descriptor::config_t desc_cfg;
        descriptor::create(ep, &desc_cfg, CLUSTER_FLAG_SERVER);
        esp_matter::endpoint::add_device_type(ep, 0x0302 /* Temperature Sensor */, 2);
        cluster_t *cl = esp_matter::cluster::create(ep, TemperatureMeasurement::Id, CLUSTER_FLAG_SERVER);
        global::attribute::create_cluster_revision(cl, 1);
        global::attribute::create_feature_map(cl, 0);
        esp_matter::attribute::create(cl, TemperatureMeasurement::Attributes::MeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_int16(nullable<int16_t>()));
        esp_matter::attribute::create(cl, TemperatureMeasurement::Attributes::MinMeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_int16(nullable<int16_t>(-4000)));
        esp_matter::attribute::create(cl, TemperatureMeasurement::Attributes::MaxMeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_int16(nullable<int16_t>(12500)));
        return ep;
    }
    case SLOT_TYPE_OCCUPANCY: {
        /* Build the Occupancy Sensor as a plain ember-stored cluster (same as the
         * Contact/Temperature sensors). The occupancy_sensor::create() helper
         * registers Occupancy with external/managed storage, so attribute::update()
         * never writes it and it stays 0 in the data model. Occupancy and the two
         * SensorType attributes are mandatory; PIR (type 0, bitmap bit0). */
        endpoint_t *ep = esp_matter::endpoint::create(node, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) return NULL;
        descriptor::config_t desc_cfg;
        descriptor::create(ep, &desc_cfg, CLUSTER_FLAG_SERVER);
        esp_matter::endpoint::add_device_type(ep, 0x0107 /* Occupancy Sensor */, 4);
        cluster_t *cl = esp_matter::cluster::create(ep, OccupancySensing::Id, CLUSTER_FLAG_SERVER);
        global::attribute::create_cluster_revision(cl, 5);
        global::attribute::create_feature_map(cl, 1 /* PIR */);
        esp_matter::attribute::create(cl, OccupancySensing::Attributes::Occupancy::Id,
                                      ATTRIBUTE_FLAG_NONE, esp_matter_bitmap8(0));
        esp_matter::attribute::create(cl, OccupancySensing::Attributes::OccupancySensorType::Id,
                                      ATTRIBUTE_FLAG_NONE, esp_matter_enum8(0 /* PIR */));
        esp_matter::attribute::create(cl, OccupancySensing::Attributes::OccupancySensorTypeBitmap::Id,
                                      ATTRIBUTE_FLAG_NONE, esp_matter_bitmap8(1 /* PIR */));
        return ep;
    }
    case SLOT_TYPE_GENERIC_SWITCH:
    case SLOT_TYPE_GENERIC_SWITCH_LATCHING:
    case SLOT_TYPE_GENERIC_SWITCH_ROCKER: {
        /* Generic Switch (Switch server) for button events to controllers, plus
         * the same OnOff/Level/Color clients + Binding as ONOFF_TOGGLE so the
         * slot can also drive bound lights directly. ROCKER is a momentary
         * switch like the push-button slot, as Apple Home does not support the
         * latching one. */
        namespace swf = esp_matter::cluster::switch_cluster::feature;
        esp_matter::endpoint::generic_switch::config_t cfg;
        if (type == SLOT_TYPE_GENERIC_SWITCH_LATCHING) {
            cfg.switch_cluster.feature_flags = swf::latching_switch::get_id();
        } else {
            cfg.switch_cluster.feature_flags = swf::momentary_switch::get_id() |
                swf::momentary_switch_release::get_id() |
                swf::momentary_switch_long_press::get_id() |
                swf::momentary_switch_multi_press::get_id();
            cfg.switch_cluster.features.momentary_switch_multi_press.multi_press_max = 2;
        }
        endpoint_t *ep = esp_matter::endpoint::generic_switch::create(node, &cfg, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) return NULL;
        esp_matter::cluster::on_off::create(ep, NULL, CLUSTER_FLAG_CLIENT);
        level_control::config_t lvl_cfg;
        level_control::create(ep, &lvl_cfg, CLUSTER_FLAG_CLIENT);
        color_control::config_t cc_cfg;
        color_control::create(ep, &cc_cfg, CLUSTER_FLAG_CLIENT);
        binding::config_t bind_cfg;
        binding::create(ep, &bind_cfg, CLUSTER_FLAG_SERVER);
        return ep;
    }
    case SLOT_TYPE_RELAY: {
        on_off_light::config_t cfg;
        cfg.on_off.on_off = relay_get_ch(channel);
        return on_off_light::create(node, &cfg, ENDPOINT_FLAG_NONE, NULL);
    }
    case SLOT_TYPE_CONTACT: {
        /* Build the Contact Sensor the same way as Occupancy: a plain ember-stored
         * BooleanState cluster. The contact_sensor::create() helper registers a
         * code-driven BooleanState server whose StateValue is "managed internally",
         * which makes attribute::update() fail with ESP_ERR_NOT_SUPPORTED (262).
         * Creating the cluster generically keeps StateValue writable via the
         * esp-matter attribute store. */
        endpoint_t *ep = esp_matter::endpoint::create(node, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) return NULL;
        descriptor::config_t desc_cfg;
        descriptor::create(ep, &desc_cfg, CLUSTER_FLAG_SERVER);
        esp_matter::endpoint::add_device_type(ep, 0x0015 /* Contact Sensor */, 1);
        cluster_t *cl = esp_matter::cluster::create(ep, BooleanState::Id, CLUSTER_FLAG_SERVER);
        global::attribute::create_cluster_revision(cl, 1);
        global::attribute::create_feature_map(cl, 0);
        esp_matter::attribute::create(cl, BooleanState::Attributes::StateValue::Id,
                                      ATTRIBUTE_FLAG_NONE, esp_matter_bool(false));
        return ep;
    }
    case SLOT_TYPE_ILLUMINANCE: {
        /* Plain ember-stored IlluminanceMeasurement cluster (same approach as the
         * Contact/Temperature sensors) so MeasuredValue is writable from Lua via
         * attribute::update(). MeasuredValue/Min/Max are nullable uint16; the
         * value is the Matter-encoded lux (10000*log10(lux)+1). */
        endpoint_t *ep = esp_matter::endpoint::create(node, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) return NULL;
        descriptor::config_t desc_cfg;
        descriptor::create(ep, &desc_cfg, CLUSTER_FLAG_SERVER);
        esp_matter::endpoint::add_device_type(ep, 0x0106 /* Light Sensor */, 2);
        cluster_t *cl = esp_matter::cluster::create(ep, IlluminanceMeasurement::Id, CLUSTER_FLAG_SERVER);
        global::attribute::create_cluster_revision(cl, 3);
        global::attribute::create_feature_map(cl, 0);
        esp_matter::attribute::create(cl, IlluminanceMeasurement::Attributes::MeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_uint16(nullable<uint16_t>()));
        esp_matter::attribute::create(cl, IlluminanceMeasurement::Attributes::MinMeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_uint16(nullable<uint16_t>(1)));
        esp_matter::attribute::create(cl, IlluminanceMeasurement::Attributes::MaxMeasuredValue::Id,
                                      ATTRIBUTE_FLAG_NULLABLE, esp_matter_nullable_uint16(nullable<uint16_t>(0xFFFE)));
        return ep;
    }
    case SLOT_TYPE_POWER: {
        /* Electrical Sensor device with an ElectricalPowerMeasurement cluster,
         * driven from Lua via matter_update_power_ep(). electrical_sensor::create
         * sets up descriptor + power_topology + the mandatory ActivePower
         * attribute; the optional Voltage/ActiveCurrent/Frequency attributes are
         * added here so Lua can report them too (all nullable int64, mW/mV/mA/mHz). */
        electrical_sensor::config_t pm_cfg;
        PmDelegate *pm_d = pm_sensor_config(pm_cfg);
        endpoint_t *ep = electrical_sensor::create(node, &pm_cfg, ENDPOINT_FLAG_NONE, NULL);
        if (!ep) { delete pm_d; return NULL; }
        pm_delegate_register(endpoint::get_id(ep), pm_d);
        cluster_t *epm = cluster::get(ep, ElectricalPowerMeasurement::Id);
        if (epm) {
            electrical_power_measurement::attribute::create_voltage(epm, nullable<int64_t>());
            electrical_power_measurement::attribute::create_active_current(epm, nullable<int64_t>());
            electrical_power_measurement::attribute::create_frequency(epm, nullable<int64_t>());
        }
        return ep;
    }
    default:
        return NULL;
    }
}

static const char *slot_type_name(script_slot_type_t type)
{
    switch (type) {
    case SLOT_TYPE_ONOFF_TOGGLE: return "OnOff Toggle+Dim+Color (client)";
    case SLOT_TYPE_ONOFF_STATE:  return "OnOff State-Follow (client)";
    case SLOT_TYPE_TEMPERATURE:  return "Temperature Sensor";
    case SLOT_TYPE_OCCUPANCY:    return "Occupancy Sensor";
    case SLOT_TYPE_RELAY:        return "OnOff Light (relay)";
    case SLOT_TYPE_CONTACT:      return "Contact Sensor (BooleanState)";
    case SLOT_TYPE_ILLUMINANCE:  return "Illuminance Sensor";
    case SLOT_TYPE_POWER:        return "Electrical Power Measurement";
    case SLOT_TYPE_GENERIC_SWITCH: return "Generic Switch (momentary) + OnOff client";
    case SLOT_TYPE_GENERIC_SWITCH_LATCHING: return "Generic Switch (latching) + OnOff client";
    case SLOT_TYPE_GENERIC_SWITCH_ROCKER: return "Generic Switch (rocker as momentary) + OnOff client";
    default:                     return "Unknown";
    }
}

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
/* OpenThread stores the MLE device mode in its network info, so the sleepy MTD
 * mode of a temporary WiFi window survives a reboot taken before the window
 * restored it. esp-matter then asks for the router role on a node that reports
 * itself as an MTD, otThreadSetRouterEligible() answers NotCapable, and
 * esp-matter returns early — skipping StartThreadTask(). The result is a netif
 * that is up while no task ever drives MLE: the node stays detached forever and
 * only a factory reset gets it back. Put the FTD mode back and launch the task
 * esp-matter did not. */
static void thread_recover_full_device_mode(void)
{
    bool recovered = false;

    chip::DeviceLayer::ThreadStackMgr().LockThreadStack();
    otInstance *instance = esp_openthread_get_instance();
    if (instance != nullptr) {
        otLinkModeConfig mode = otThreadGetLinkMode(instance);
        if (!mode.mDeviceType) {
            mode.mDeviceType   = true;
            mode.mRxOnWhenIdle = true;
            mode.mNetworkData  = true;
            otError err = otThreadSetLinkMode(instance, mode);
            if (err == OT_ERROR_NONE) {
                err = otThreadSetRouterEligible(instance, true);
            }
            if (err != OT_ERROR_NONE) {
                ESP_LOGE(TAG, "Thread stayed an MTD after boot and could not be "
                              "restored to a full Thread device: %d", err);
            } else {
                recovered = true;
            }
        }
    }
    chip::DeviceLayer::ThreadStackMgr().UnlockThreadStack();

    if (!recovered) {
        return;
    }

    ESP_LOGW(TAG, "Thread booted as an MTD (leftover sleepy mode) — full Thread "
                  "device restored, starting the Thread task esp-matter skipped");
    CHIP_ERROR cerr = chip::DeviceLayer::ThreadStackMgr().StartThreadTask();
    if (cerr != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Thread task start failed: %" CHIP_ERROR_FORMAT, cerr.Format());
    }
}
#endif

extern "C" esp_err_t matter_start(const script_slot_type_t *slot_types,
                                  const uint8_t *slot_channels, uint8_t num_slots)
{
    /* Store slot types for later use by update functions */
    s_num_slots = (num_slots > SCRIPT_MAX_SLOTS) ? SCRIPT_MAX_SLOTS : num_slots;
    for (int i = 0; i < s_num_slots; i++) {
        s_slot_types[i] = slot_types[i];
        s_slot_channels[i] = slot_channels[i];
        s_slot_endpoints[i] = 0;
    }

    /* Node (root) */
    node::config_t node_cfg;
    node_t *node = node::create(&node_cfg, attribute_update_cb, identify_cb);
    if (!node) { ESP_LOGE(TAG, "node create failed"); return ESP_FAIL; }

    /* Create endpoints dynamically based on slot configuration */
    for (int i = 0; i < s_num_slots; i++) {
        if (slot_types[i] == SLOT_TYPE_NONE) continue;

        endpoint_t *ep = create_endpoint_for_type(node, slot_types[i], s_slot_channels[i]);
        if (ep) {
            s_slot_endpoints[i] = endpoint::get_id(ep);
            if (slot_types[i] == SLOT_TYPE_RELAY)
                ESP_LOGI(TAG, "Slot %d: EP%u = %s ch%u", i, s_slot_endpoints[i],
                         slot_type_name(slot_types[i]), s_slot_channels[i] + 1);
            else
                ESP_LOGI(TAG, "Slot %d: EP%u = %s", i, s_slot_endpoints[i],
                         slot_type_name(slot_types[i]));
        } else {
            ESP_LOGW(TAG, "Slot %d: failed to create endpoint for type %d", i, slot_types[i]);
        }
    }

    /* Electrical Power Measurement endpoint(s) — on PM hardware.
     * 1PM Gen4 (BL0942): one channel. 2PM Gen4 (ADE7953): two channels.
     * Power Strip: one per outlet on the EU model, none on the US model.
     * electrical_sensor::create sets up descriptor + power_topology +
     * electrical_power_measurement (with the mandatory ActivePower attribute).
     * The optional Voltage/ActiveCurrent/Frequency attributes are added here so
     * matter_update_power_ch() can report them. */
    {
        int pm_channels = 0;
        switch (hw_profile()->pm_type) {
        case PM_BL0942:    pm_channels = 1; break;
        case PM_ADE7953:   pm_channels = 2; break;
        case PM_STRIP_SPI: pm_channels = strip_meter_outlets(); break;
        default:           break;
        }
        for (int ch = 0; ch < pm_channels; ch++) {
            electrical_sensor::config_t pm_cfg;
            PmDelegate *pm_d = pm_sensor_config(pm_cfg);
            endpoint_t *pm_ep = electrical_sensor::create(node, &pm_cfg, ENDPOINT_FLAG_NONE, NULL);
            if (pm_ep) {
                pm_delegate_register(endpoint::get_id(pm_ep), pm_d);
                cluster_t *epm = cluster::get(pm_ep, ElectricalPowerMeasurement::Id);
                if (epm) {
                    electrical_power_measurement::attribute::create_voltage(epm, nullable<int64_t>());
                    electrical_power_measurement::attribute::create_active_current(epm, nullable<int64_t>());
                    electrical_power_measurement::attribute::create_frequency(epm, nullable<int64_t>());
                }
                s_pm_endpoint[ch] = endpoint::get_id(pm_ep);
                ESP_LOGI(TAG, "EP%u = Electrical Power Measurement (ch%d)",
                         s_pm_endpoint[ch], ch);
            } else {
                ESP_LOGW(TAG, "failed to create electrical sensor endpoint (ch%d)", ch);
            }
        }
    }

    /* OTA cluster requestor */
    esp_matter_ota_requestor_init();

    /* The Matter OTA requestor applies images with esp_ota_set_boot_partition(),
     * which writes the ESP-IDF otadata format and thereby overwrites the stock
     * loader's SH0S boot-select. Once the image is applied (but before the
     * requestor reboots) mirror the new slot back into a valid SH0S so the
     * stock loader actually boots the freshly downloaded image. */
    CHIP_ERROR cerr = chip::DeviceLayer::PlatformMgr().AddEventHandler(shelly_ota_apply_handler, 0);
    if (cerr != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "OTA apply handler not registered: %" CHIP_ERROR_FORMAT, cerr.Format());
    }

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    cerr = chip::DeviceLayer::PlatformMgr().AddEventHandler(thread_netdata_handler, 0);
    if (cerr != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Thread network-data handler not registered: %" CHIP_ERROR_FORMAT,
                 cerr.Format());
    }
#endif

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    esp_openthread_platform_config_t ot_cfg = {
        .radio_config = ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG(),
        .host_config  = ESP_OPENTHREAD_DEFAULT_HOST_CONFIG(),
        .port_config  = ESP_OPENTHREAD_DEFAULT_PORT_CONFIG(),
    };
    set_openthread_platform_config(&ot_cfg);
#endif

    /* Start the stack */
    esp_err_t err = esp_matter::start(NULL);
    if (err != ESP_OK) { ESP_LOGE(TAG, "esp_matter::start: %d", err); return err; }

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    thread_recover_full_device_mode();
#endif

    /* After esp_matter::start(): the first timer is armed with ScheduleWork(),
     * which needs a running CHIP event loop. */
    keepalive_init();

    /* Force-init BindingManager so binding table loads from NVS immediately,
     * regardless of DNS-SD / network state.  Must run on CHIP thread. */
    cerr = chip::DeviceLayer::PlatformMgr().ScheduleWork(force_binding_manager_init, 0);
    if (cerr != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "BindingManager init not scheduled: %" CHIP_ERROR_FORMAT, cerr.Format());
    }

    return ESP_OK;
}
