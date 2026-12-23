#include "thread_network.h"

#include <string.h>

#include <esp_log.h>
#include <esp_openthread.h>
#include <esp_openthread_lock.h>
#include <openthread/dataset.h>
#include <openthread/dataset_ftd.h>
#include <openthread/ip6.h>
#include <openthread/link.h>
#include <openthread/thread.h>
#include <openthread/thread_ftd.h>

static const char *TAG = "thread_net";
static const char *kNetworkName = "TimmerflotteESP"; // max. 16 Zeichen

esp_err_t thread_net_ensure_started()
{
    otInstance *ot = esp_openthread_get_instance();
    if (!ot) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_OK;
    esp_openthread_lock_acquire(portMAX_DELAY);

    if (!otDatasetIsCommissioned(ot)) {
        otOperationalDataset ds;
        memset(&ds, 0, sizeof(ds));
        otError err = otDatasetCreateNewNetwork(ot, &ds);
        if (err == OT_ERROR_NONE) {
            memset(&ds.mNetworkName, 0, sizeof(ds.mNetworkName));
            strncpy(ds.mNetworkName.m8, kNetworkName, OT_NETWORK_NAME_MAX_SIZE);
            ds.mComponents.mIsNetworkNamePresent = true;
            err = otDatasetSetActive(ot, &ds);
        }
        if (err != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "Thread-Dataset konnte nicht angelegt werden: %d", err);
            ret = ESP_FAIL;
        } else {
            ESP_LOGI(TAG, "Neues Thread-Netz '%s' angelegt", kNetworkName);
        }
    }

    if (ret == ESP_OK) {
        if (!otIp6IsEnabled(ot)) {
            otIp6SetEnabled(ot, true);
        }
        if (otThreadGetDeviceRole(ot) == OT_DEVICE_ROLE_DISABLED) {
            otThreadSetEnabled(ot, true);
            ESP_LOGI(TAG, "Thread gestartet");
        }
    }

    esp_openthread_lock_release();
    return ret;
}

bool thread_net_get_active_tlvs(uint8_t *buf, size_t *len)
{
    otInstance *ot = esp_openthread_get_instance();
    if (!ot || !buf || !len) {
        return false;
    }
    otOperationalDatasetTlvs tlvs;
    esp_openthread_lock_acquire(portMAX_DELAY);
    otError err = otDatasetGetActiveTlvs(ot, &tlvs);
    esp_openthread_lock_release();
    if (err != OT_ERROR_NONE || tlvs.mLength > *len) {
        return false;
    }
    memcpy(buf, tlvs.mTlvs, tlvs.mLength);
    *len = tlvs.mLength;
    return true;
}

void thread_net_get_info(thread_net_info_t *out)
{
    memset(out, 0, sizeof(*out));
    strcpy(out->role, "aus");
    otInstance *ot = esp_openthread_get_instance();
    if (!ot) {
        return;
    }
    out->ready = true;
    esp_openthread_lock_acquire(portMAX_DELAY);
    out->has_dataset = otDatasetIsCommissioned(ot);
    strncpy(out->role, otThreadDeviceRoleToString(otThreadGetDeviceRole(ot)), sizeof(out->role) - 1);
    const char *name = otThreadGetNetworkName(ot);
    if (name) {
        strncpy(out->network_name, name, sizeof(out->network_name) - 1);
    }
    out->pan_id = otLinkGetPanId(ot);
    out->channel = otLinkGetChannel(ot);
    esp_openthread_lock_release();
}

bool thread_net_child_signal(const uint8_t ip6[16], int8_t *rssi, uint8_t *lqi)
{
    otInstance *ot = esp_openthread_get_instance();
    if (!ot) {
        return false;
    }
    bool found = false;
    esp_openthread_lock_acquire(portMAX_DELAY);
    const uint16_t max = otThreadGetMaxAllowedChildren(ot);
    for (uint16_t i = 0; i < max && !found; i++) {
        otChildInfo info;
        if (otThreadGetChildInfoByIndex(ot, i, &info) != OT_ERROR_NONE) {
            continue;
        }
        otChildIp6AddressIterator it = OT_CHILD_IP6_ADDRESS_ITERATOR_INIT;
        otIp6Address a;
        while (otThreadGetChildNextIp6Address(ot, i, &it, &a) == OT_ERROR_NONE) {
            if (memcmp(a.mFields.m8, ip6, 16) == 0) {
                *rssi = info.mAverageRssi;
                *lqi = info.mLinkQualityIn;
                found = info.mAverageRssi < 0; // 127 = noch kein Wert
                break;
            }
        }
    }
    esp_openthread_lock_release();
    if (!found) {
        *rssi = 0;
        *lqi = 0;
    }
    return found;
}
