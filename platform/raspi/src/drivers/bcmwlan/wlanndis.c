//
// wlanndis.c - NDIS 6 Native 802.11 miniport (Extensible Station), CEonPi
//
// Ported from our USB Wi-Fi driver rtwlanu. NDIS loads the DLL again for the
// adapter BCMWLAN1 (NdisRegisterAdapter in RegisterThread) and calls
// DriverEntry, then MiniportInitializeEx. Native Wi-Fi binds to the adapter
// (the registry marks it "Wireless") and drives it with DOT11 OIDs; requests
// that take time go to the connection thread (conn.c).
//
// Data: the OS builds and parses 802.11 data frames, the chip's firmware wants
// Ethernet frames, so the header is converted both ways here. Sends are copied
// and completed at once. Received frames are copied into one buffer and
// indicated with NDIS_RECEIVE_FLAGS_RESOURCES, serialized by csNdis so that
// pause and halt never race an indication. The firmware encrypts and decrypts.
//
#include "bcmwlan.h"
#include <ndis.h>

#define WN_RX_BUFFERS         8
#define WN_DATA_LOG_MAX       3       // first data frames logged each way
#define WN_REG_RETRIES        30
#define WN_REG_RETRY_MS       2000
#define WN_RX_BUF_SIZE        2048
#define WN_NUM_RATES          (sizeof(s_abRates) / sizeof(s_abRates[0]))
#define WN_LISTEN_INTERVAL    10

#ifndef IF_TYPE_IEEE80211
#define IF_TYPE_IEEE80211       71
#endif

// NDIS version in the driver characteristics. ndis.h defines
// NDIS_MINIPORT_MAJOR/MINOR_VERSION only without NDIS_WRAPPER, which the
// build defines (as for the in-tree ar6k2_nwf sample, which also uses its
// own constants).
#define WN_NDIS_MAJOR         6
#define WN_NDIS_MINOR         0

#define WN_NDIS_MTU           1500
#define WN_MPDU_MAX           2346
#define WN_LINK_SPEED         54000000    // bit/s (802.11g)
#define WN_MCAST_MAX          32
#define WN_VENDOR_ID          0x001018    // Broadcom OUI 00:10:18
#define WN_DRIVER_VERSION     0x00010000

// ExtSTA table sizes (OID_DOT11_EXTSTA_CAPABILITY and the attributes)
#define WN_SCAN_SSID_MAX      4
#define WN_DESIRED_BSSID_MAX  8
#define WN_DESIRED_SSID_MAX   1
#define WN_EXCLUDED_MAC_MAX   4
#define WN_PRIV_EXEMPT_MAX    32
#define BW_KEY_MAPPING_MAX    32
#define WN_DEFAULT_KEY_MAX    4
#define WN_WEP_KEY_MAX        13
#define WN_PMKID_MAX          3

#define WN_OID_LOG_SLOTS      160
#define WN_OID_LOG_MAX        1
#define WN_OID_SET_LOG_MAX    20

// The one attached chip, for MiniportInitializeEx.
static PBW_ADAPTER s_pAdapter = NULL;
static NDIS_HANDLE s_hDriver = NULL;

static WCHAR s_szMiniport[] = L"BCMWLAN";
static WCHAR s_szInstance[] = L"BCMWLAN1";
static const CHAR s_szVendor[] = "Raspberry Pi onboard Wi-Fi, BCM43430 (bcmwlan)";

// Rates in 500 kbit/s units: CCK 1, 2, 5.5, 11, OFDM 6..54
static const UCHAR s_abRates[] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };

// Authentication / cipher pairs offered to the OS: open and WPA2-PSK (CCMP).
// Open + WEP is advertised but not implemented (WEP networks will fail to
// connect): nwifi.dll's ExtSTA layer (UpdatePrivacySupported) marks the
// adapter as privacy-capable only if some pair has the enabled
// authentication algorithm and a cipher other than NONE; without that it
// refuses OID_DOT11_EXCLUDE_UNENCRYPTED (even FALSE) with NOT_SUPPORTED and
// the open-network connect fails before OID_DOT11_CONNECT_REQUEST.
static const DOT11_AUTH_CIPHER_PAIR s_aUcastPairs[] =
{
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP40 },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP104 },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP },
    { DOT11_AUTH_ALGO_RSNA_PSK,   DOT11_CIPHER_ALGO_CCMP },
};
static const DOT11_AUTH_CIPHER_PAIR s_aMcastPairs[] =
{
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP40 },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP104 },
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_WEP },
    { DOT11_AUTH_ALGO_RSNA_PSK,   DOT11_CIPHER_ALGO_CCMP },
};
static const DOT11_AUTH_CIPHER_PAIR s_aAdhocPairs[] =
{
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
};
#define WN_COUNT(a)           (sizeof(a) / sizeof((a)[0]))

// OIDs whose value is one BOOLEAN, USHORT or ULONG. Settable ones keep what
// the OS sets (reset to the default by Initialize and by a reset request
// with bSetDefaultMIB).
typedef struct
{
    NDIS_OID    Oid;
    UCHAR       cb;             // 1 = BOOLEAN, 2 = USHORT, 4 = ULONG
    BOOLEAN     fSettable;
    ULONG       ulDefault;
    ULONG       ulValue;
} WN_OID_VALUE;

static WN_OID_VALUE s_aValues[] =
{
    { OID_GEN_HARDWARE_STATUS,              4, FALSE, NdisHardwareStatusReady, 0 },
    { OID_GEN_MEDIA_SUPPORTED,              4, FALSE, NdisMediumNative802_11, 0 },
    { OID_GEN_MEDIA_IN_USE,                 4, FALSE, NdisMediumNative802_11, 0 },
    { OID_GEN_PHYSICAL_MEDIUM,              4, FALSE, NdisPhysicalMediumNative802_11, 0 },
    { OID_GEN_MAXIMUM_LOOKAHEAD,            4, FALSE, WN_NDIS_MTU, 0 },
    { OID_GEN_CURRENT_LOOKAHEAD,            4, TRUE,  WN_NDIS_MTU, 0 },
    { OID_GEN_MAXIMUM_FRAME_SIZE,           4, FALSE, WN_NDIS_MTU, 0 },
    { OID_GEN_MAXIMUM_TOTAL_SIZE,           4, FALSE, WN_NDIS_MTU + 32, 0 },
    { OID_GEN_LINK_SPEED,                   4, FALSE, WN_LINK_SPEED / 100, 0 },
    { OID_GEN_TRANSMIT_BUFFER_SPACE,        4, FALSE, WN_MPDU_MAX * 4, 0 },
    { OID_GEN_RECEIVE_BUFFER_SPACE,         4, FALSE, WN_RX_BUF_SIZE * WN_RX_BUFFERS, 0 },
    { OID_GEN_TRANSMIT_BLOCK_SIZE,          4, FALSE, WN_MPDU_MAX, 0 },
    { OID_GEN_RECEIVE_BLOCK_SIZE,           4, FALSE, WN_MPDU_MAX, 0 },
    { OID_GEN_VENDOR_ID,                    4, FALSE, WN_VENDOR_ID, 0 },
    { OID_GEN_VENDOR_DRIVER_VERSION,        4, FALSE, WN_DRIVER_VERSION, 0 },
    { OID_GEN_DRIVER_VERSION,               2, FALSE, 0x0600, 0 },
    { OID_GEN_CURRENT_PACKET_FILTER,        4, TRUE,  0, 0 },
    { OID_GEN_MAC_OPTIONS,                  4, FALSE, NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                                                      NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                                                      NDIS_MAC_OPTION_NO_LOOPBACK, 0 },
    { OID_GEN_MEDIA_CONNECT_STATUS,         4, FALSE, NdisMediaStateConnected, 0 },
    { OID_GEN_TRANSMIT_QUEUE_LENGTH,        4, FALSE, 0, 0 },
    { OID_802_3_MAXIMUM_LIST_SIZE,          4, FALSE, WN_MCAST_MAX, 0 },
    { OID_DOT11_MAXIMUM_LIST_SIZE,          4, FALSE, WN_MCAST_MAX, 0 },
    { OID_DOT11_MPDU_MAX_LENGTH,            4, FALSE, WN_MPDU_MAX, 0 },
    { OID_DOT11_CURRENT_PACKET_FILTER,      4, TRUE,  0, 0 },
    { OID_DOT11_ATIM_WINDOW,                4, TRUE,  0, 0 },
    { OID_DOT11_NIC_POWER_STATE,            1, TRUE,  TRUE, 0 },
    { OID_DOT11_HARDWARE_PHY_STATE,         1, FALSE, TRUE, 0 },
    { OID_DOT11_CF_POLLABLE,                1, FALSE, FALSE, 0 },
    { OID_DOT11_BEACON_PERIOD,              4, TRUE,  100, 0 },
    { OID_DOT11_RTS_THRESHOLD,              4, TRUE,  2347, 0 },
    { OID_DOT11_SHORT_RETRY_LIMIT,          4, TRUE,  7, 0 },
    { OID_DOT11_LONG_RETRY_LIMIT,           4, TRUE,  4, 0 },
    { OID_DOT11_FRAGMENTATION_THRESHOLD,    4, TRUE,  WN_MPDU_MAX, 0 },
    { OID_DOT11_MAX_TRANSMIT_MSDU_LIFETIME, 4, TRUE,  512, 0 },
    { OID_DOT11_MAX_RECEIVE_LIFETIME,       4, TRUE,  512, 0 },
    { OID_DOT11_CURRENT_REG_DOMAIN,         4, FALSE, DOT11_REG_DOMAIN_ETSI, 0 },
    { OID_DOT11_TEMP_TYPE,                  4, FALSE, dot11_temp_type_1, 0 },
    { OID_DOT11_DIVERSITY_SUPPORT,          4, FALSE, dot11_diversity_support_notsupported, 0 },
    { OID_DOT11_CURRENT_TX_POWER_LEVEL,     4, TRUE,  1, 0 },
    { OID_DOT11_CCA_MODE_SUPPORTED,         4, FALSE, DOT11_CCA_MODE_ED_and_CS, 0 },
    { OID_DOT11_CURRENT_CCA_MODE,           4, TRUE,  DOT11_CCA_MODE_ED_and_CS, 0 },
    { OID_DOT11_ED_THRESHOLD,               4, TRUE,  (ULONG)-62, 0 },
    { OID_DOT11_MULTI_DOMAIN_CAPABILITY_IMPLEMENTED, 1, FALSE, FALSE, 0 },
    { OID_DOT11_MULTI_DOMAIN_CAPABILITY_ENABLED,     1, TRUE,  FALSE, 0 },
    { OID_DOT11_SHORT_PREAMBLE_OPTION_IMPLEMENTED,   1, FALSE, TRUE, 0 },
    { OID_DOT11_PBCC_OPTION_IMPLEMENTED,             1, FALSE, FALSE, 0 },
    { OID_DOT11_ERP_PBCC_OPTION_IMPLEMENTED,         1, FALSE, FALSE, 0 },
    { OID_DOT11_ERP_PBCC_OPTION_ENABLED,             1, TRUE,  FALSE, 0 },
    { OID_DOT11_DSSS_OFDM_OPTION_IMPLEMENTED,        1, FALSE, FALSE, 0 },
    { OID_DOT11_DSSS_OFDM_OPTION_ENABLED,            1, TRUE,  FALSE, 0 },
    { OID_DOT11_SHORT_SLOT_TIME_OPTION_IMPLEMENTED,  1, FALSE, TRUE, 0 },
    { OID_DOT11_SHORT_SLOT_TIME_OPTION_ENABLED,      1, TRUE,  TRUE, 0 },
    { OID_DOT11_POWER_MGMT_REQUEST,         4, TRUE,  DOT11_POWER_SAVING_NO_POWER_SAVING, 0 },
    { OID_DOT11_EXCLUDE_UNENCRYPTED,        1, TRUE,  FALSE, 0 },
    { OID_DOT11_DESIRED_BSS_TYPE,           4, TRUE,  dot11_BSS_type_infrastructure, 0 },
    { OID_DOT11_CIPHER_DEFAULT_KEY_ID,      4, TRUE,  0, 0 },
    { OID_DOT11_CURRENT_PHY_ID,             4, TRUE,  0, 0 },
    { OID_DOT11_MEDIA_STREAMING_ENABLED,    1, TRUE,  FALSE, 0 },
    { OID_DOT11_UNREACHABLE_DETECTION_THRESHOLD, 4, TRUE, 2000, 0 },
    { OID_DOT11_UNICAST_USE_GROUP_ENABLED,  1, TRUE,  FALSE, 0 },
    { OID_DOT11_AUTO_CONFIG_ENABLED,        4, TRUE,  DOT11_PHY_AUTO_CONFIG_ENABLED_FLAG |
                                                      DOT11_MAC_AUTO_CONFIG_ENABLED_FLAG, 0 },
    { OID_DOT11_SAFE_MODE_ENABLED,          1, TRUE,  FALSE, 0 },
    { OID_DOT11_HIDDEN_NETWORK_ENABLED,     1, TRUE,  FALSE, 0 },
};

// Every OID handled below (OID_GEN_SUPPORTED_LIST).
static NDIS_OID s_aSupportedOids[] =
{
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_LINK_SPEED,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_TRANSMIT_QUEUE_LENGTH,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_RCV_CRC_ERROR,
    OID_GEN_STATISTICS,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_PNP_QUERY_POWER,
    OID_PNP_SET_POWER,
    OID_DOT11_PERMANENT_ADDRESS,
    OID_DOT11_CURRENT_ADDRESS,
    OID_DOT11_MAC_ADDRESS,
    OID_DOT11_STATION_ID,
    OID_DOT11_MULTICAST_LIST,
    OID_DOT11_MAXIMUM_LIST_SIZE,
    OID_DOT11_MPDU_MAX_LENGTH,
    OID_DOT11_OPERATION_MODE_CAPABILITY,
    OID_DOT11_CURRENT_OPERATION_MODE,
    OID_DOT11_CURRENT_PACKET_FILTER,
    OID_DOT11_ATIM_WINDOW,
    OID_DOT11_SCAN_REQUEST,
    OID_DOT11_RESET_REQUEST,
    OID_DOT11_NIC_POWER_STATE,
    OID_DOT11_OPTIONAL_CAPABILITY,
    OID_DOT11_CURRENT_OPTIONAL_CAPABILITY,
    OID_DOT11_CF_POLLABLE,
    OID_DOT11_OPERATIONAL_RATE_SET,
    OID_DOT11_BEACON_PERIOD,
    OID_DOT11_RTS_THRESHOLD,
    OID_DOT11_SHORT_RETRY_LIMIT,
    OID_DOT11_LONG_RETRY_LIMIT,
    OID_DOT11_FRAGMENTATION_THRESHOLD,
    OID_DOT11_MAX_TRANSMIT_MSDU_LIFETIME,
    OID_DOT11_MAX_RECEIVE_LIFETIME,
    OID_DOT11_SUPPORTED_PHY_TYPES,
    OID_DOT11_CURRENT_REG_DOMAIN,
    OID_DOT11_TEMP_TYPE,
    OID_DOT11_DIVERSITY_SUPPORT,
    OID_DOT11_SUPPORTED_POWER_LEVELS,
    OID_DOT11_CURRENT_TX_POWER_LEVEL,
    OID_DOT11_CURRENT_CHANNEL,
    OID_DOT11_CCA_MODE_SUPPORTED,
    OID_DOT11_CURRENT_CCA_MODE,
    OID_DOT11_ED_THRESHOLD,
    OID_DOT11_REG_DOMAINS_SUPPORT_VALUE,
    OID_DOT11_SUPPORTED_TX_ANTENNA,
    OID_DOT11_SUPPORTED_RX_ANTENNA,
    OID_DOT11_DIVERSITY_SELECTION_RX,
    OID_DOT11_SUPPORTED_DATA_RATES_VALUE,
    OID_DOT11_MULTI_DOMAIN_CAPABILITY_IMPLEMENTED,
    OID_DOT11_MULTI_DOMAIN_CAPABILITY_ENABLED,
    OID_DOT11_SHORT_PREAMBLE_OPTION_IMPLEMENTED,
    OID_DOT11_PBCC_OPTION_IMPLEMENTED,
    OID_DOT11_ERP_PBCC_OPTION_IMPLEMENTED,
    OID_DOT11_ERP_PBCC_OPTION_ENABLED,
    OID_DOT11_DSSS_OFDM_OPTION_IMPLEMENTED,
    OID_DOT11_DSSS_OFDM_OPTION_ENABLED,
    OID_DOT11_SHORT_SLOT_TIME_OPTION_IMPLEMENTED,
    OID_DOT11_SHORT_SLOT_TIME_OPTION_ENABLED,
    OID_DOT11_ENUM_BSS_LIST,
    OID_DOT11_FLUSH_BSS_LIST,
    OID_DOT11_POWER_MGMT_REQUEST,
    OID_DOT11_DESIRED_SSID_LIST,
    OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST,
    OID_DOT11_EXCLUDE_UNENCRYPTED,
    OID_DOT11_STATISTICS,
    OID_DOT11_DESIRED_BSSID_LIST,
    OID_DOT11_DESIRED_BSS_TYPE,
    OID_DOT11_CONNECT_REQUEST,
    OID_DOT11_DISCONNECT_REQUEST,
    OID_DOT11_ENABLED_AUTHENTICATION_ALGORITHM,
    OID_DOT11_SUPPORTED_UNICAST_ALGORITHM_PAIR,
    OID_DOT11_SUPPORTED_MULTICAST_ALGORITHM_PAIR,
    OID_DOT11_ENABLED_UNICAST_CIPHER_ALGORITHM,
    OID_DOT11_ENABLED_MULTICAST_CIPHER_ALGORITHM,
    OID_DOT11_CIPHER_DEFAULT_KEY_ID,
    OID_DOT11_CIPHER_DEFAULT_KEY,
    OID_DOT11_CIPHER_KEY_MAPPING_KEY,
    OID_DOT11_ENUM_ASSOCIATION_INFO,
    OID_DOT11_HARDWARE_PHY_STATE,
    OID_DOT11_DESIRED_PHY_LIST,
    OID_DOT11_CURRENT_PHY_ID,
    OID_DOT11_MEDIA_STREAMING_ENABLED,
    OID_DOT11_UNREACHABLE_DETECTION_THRESHOLD,
    OID_DOT11_ACTIVE_PHY_LIST,
    OID_DOT11_EXTSTA_CAPABILITY,
    OID_DOT11_DATA_RATE_MAPPING_TABLE,
    OID_DOT11_PRIVACY_EXEMPTION_LIST,
    OID_DOT11_IBSS_PARAMS,
    OID_DOT11_PMKID_LIST,
    OID_DOT11_UNICAST_USE_GROUP_ENABLED,
    OID_DOT11_PORT_STATE_NOTIFICATION,
    OID_DOT11_AUTO_CONFIG_ENABLED,
    OID_DOT11_SUPPORTED_COUNTRY_OR_REGION_STRING,
    OID_DOT11_DESIRED_COUNTRY_OR_REGION_STRING,
    OID_DOT11_SAFE_MODE_ENABLED,
    OID_DOT11_HIDDEN_NETWORK_ENABLED,
};

// Settable state that is not a single value
static ULONG s_ulOpMode;
static DOT11_SSID s_ssidDesired;
static ULONG s_nSsidDesired;
static DOT11_AUTH_ALGORITHM s_AuthAlgo;
static DOT11_CIPHER_ALGORITHM s_UcastCipher;
static DOT11_CIPHER_ALGORITHM s_McastCipher;
static UCHAR s_abMcast[WN_MCAST_MAX * 6];
static ULONG s_cbMcast;
static DWORD s_dwScanRequests;
static DWORD s_dwSendsDropped;

// Native 802.11 attributes (static: NDIS keeps no copy requirement, but
// they are large)
static DOT11_PHY_ATTRIBUTES s_PhyAttr;
static DOT11_EXTSTA_ATTRIBUTES s_ExtStaAttr;
static NDIS_PNP_CAPABILITIES s_PnpCaps;

static struct
{
    NDIS_OID    Oid;
    UCHAR       bType;
    UCHAR       bCount;
} s_aOidLog[WN_OID_LOG_SLOTS];

//------------------------------------------------------------------------------
// Helpers
//------------------------------------------------------------------------------
static void LogOid(UCHAR bType, NDIS_OID Oid, ULONG cbIn, NDIS_STATUS st,
                       ULONG cbDone, ULONG cbNeeded)
{
    static const LPCTSTR apszType[3] = { TEXT("query"), TEXT("set"), TEXT("method") };
    DWORD i;

    for (i = 0; i < WN_OID_LOG_SLOTS; i++)
    {
        if (s_aOidLog[i].bCount == 0)
        {
            s_aOidLog[i].Oid = Oid;
            s_aOidLog[i].bType = bType;
            break;
        }
        if (s_aOidLog[i].Oid == Oid && s_aOidLog[i].bType == bType)
            break;
    }
    if (i == WN_OID_LOG_SLOTS ||
        s_aOidLog[i].bCount >= ((bType == 1) ? WN_OID_SET_LOG_MAX : WN_OID_LOG_MAX))
        return;
    s_aOidLog[i].bCount++;
    BWLOG((TEXT("BCMWLAN: OID %s 0x%08x len %u -> 0x%08x (done %u, needed %u)\r\n"),
              apszType[bType], Oid, cbIn, st, cbDone, cbNeeded));
}

static NDIS_STATUS WriteInfo(PVOID pvBuf, ULONG cbBuf, const VOID *pvData, ULONG cbData,
                                 PULONG pcbWritten, PULONG pcbNeeded)
{
    if (cbBuf < cbData)
    {
        *pcbNeeded = cbData;
        return NDIS_STATUS_INVALID_LENGTH;
    }
    memcpy(pvBuf, pvData, cbData);
    *pcbWritten = cbData;
    return NDIS_STATUS_SUCCESS;
}

// A list answer: counts (uNumOfEntries, uTotalNumOfEntries) at cbCounts,
// entries at cbEntries; with cbCounts != 0 an NDIS_OBJECT_HEADER comes
// first (bRevision, cbStruct). Fills as many entries as fit.
static NDIS_STATUS WriteList(PVOID pvBuf, ULONG cbBuf, ULONG cbCounts, UCHAR bRevision,
                                 ULONG cbStruct, ULONG cbEntries, const VOID *pvEntries,
                                 ULONG cbEntry, ULONG nEntries,
                                 PULONG pcbWritten, PULONG pcbNeeded)
{
    PNDIS_OBJECT_HEADER pHdr = (PNDIS_OBJECT_HEADER)pvBuf;
    ULONG *pulCounts;
    ULONG n;

    if (cbBuf < cbEntries)
    {
        *pcbNeeded = cbEntries + cbEntry * nEntries;
        return NDIS_STATUS_INVALID_LENGTH;
    }
    memset(pvBuf, 0, cbEntries);
    if (cbCounts != 0)
    {
        pHdr->Type = NDIS_OBJECT_TYPE_DEFAULT;
        pHdr->Revision = bRevision;
        pHdr->Size = (USHORT)cbStruct;
    }
    n = (cbBuf - cbEntries) / cbEntry;
    if (n > nEntries)
        n = nEntries;
    pulCounts = (ULONG *)((UCHAR *)pvBuf + cbCounts);
    pulCounts[0] = n;
    pulCounts[1] = nEntries;
    if (n > 0)
        memcpy((UCHAR *)pvBuf + cbEntries, pvEntries, n * cbEntry);
    *pcbWritten = cbEntries + n * cbEntry;
    if (n < nEntries)
    {
        *pcbNeeded = cbEntries + cbEntry * nEntries;
        return NDIS_STATUS_BUFFER_OVERFLOW;
    }
    return NDIS_STATUS_SUCCESS;
}

// Header-counted list (Header, uNumOfEntries, uTotalNumOfEntries, entries)
#define WN_HDR_LIST(type, field, rev, entries, n) \
    WriteList(pvBuf, cbBuf, sizeof(NDIS_OBJECT_HEADER), (rev), sizeof(type), \
                  FIELD_OFFSET(type, field), (entries), sizeof(((type *)0)->field[0]), (n), \
                  pcbWritten, pcbNeeded)
// Plain list (uNumOfEntries, uTotalNumOfEntries, entries)
#define WN_PLAIN_LIST(type, field, entries, n) \
    WriteList(pvBuf, cbBuf, 0, 0, sizeof(type), \
                  FIELD_OFFSET(type, field), (entries), sizeof(((type *)0)->field[0]), (n), \
                  pcbWritten, pcbNeeded)

static WN_OID_VALUE *FindValue(NDIS_OID Oid)
{
    DWORD i;

    for (i = 0; i < WN_COUNT(s_aValues); i++)
    {
        if (s_aValues[i].Oid == Oid)
            return &s_aValues[i];
    }
    return NULL;
}

static ULONG GetValue(NDIS_OID Oid)
{
    WN_OID_VALUE *pv = FindValue(Oid);
    return pv ? pv->ulValue : 0;
}

// MIB defaults (Initialize, reset request with bSetDefaultMIB)
static void SetDefaults(void)
{
    DWORD i;

    for (i = 0; i < WN_COUNT(s_aValues); i++)
        s_aValues[i].ulValue = s_aValues[i].ulDefault;
    s_ulOpMode = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
    memset(&s_ssidDesired, 0, sizeof(s_ssidDesired));
    s_nSsidDesired = 0;
    s_AuthAlgo = DOT11_AUTH_ALGO_80211_OPEN;
    s_UcastCipher = DOT11_CIPHER_ALGO_NONE;
    s_McastCipher = DOT11_CIPHER_ALGO_NONE;
    s_cbMcast = 0;
}

static ULONG ChanToMhz(UCHAR bChan)
{
    return (bChan == 14) ? 2484 : (bChan > 14) ? 5000 + 5 * (ULONG)bChan : 2407 + 5 * (ULONG)bChan;
}

// SSID bytes to a printable wide string for the log
static void SsidText(const DOT11_SSID *pSsid, WCHAR *psz)
{
    ULONG i, n = pSsid->uSSIDLength;
    UCHAR c;

    if (n > DOT11_SSID_MAX_LENGTH)
        n = DOT11_SSID_MAX_LENGTH;
    for (i = 0; i < n; i++)
    {
        c = pSsid->ucSSID[i];
        psz[i] = (c >= 0x20 && c < 0x7F) ? (WCHAR)c : L'?';
    }
    psz[i] = 0;
}

//------------------------------------------------------------------------------
// Attributes
//------------------------------------------------------------------------------
static void FillPhyAttributes(void)
{
    DOT11_PHY_ATTRIBUTES *p = &s_PhyAttr;
    DWORD i;

    memset(p, 0, sizeof(*p));
    p->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p->Header.Revision = DOT11_PHY_ATTRIBUTES_REVISION_1;
    p->Header.Size = sizeof(DOT11_PHY_ATTRIBUTES);
    p->PhyType = dot11_phy_type_erp;
    p->bHardwarePhyState = TRUE;
    p->bSoftwarePhyState = TRUE;
    p->bCFPollable = FALSE;
    p->uMPDUMaxLength = WN_MPDU_MAX;
    p->TempType = dot11_temp_type_1;
    p->DiversitySupport = dot11_diversity_support_notsupported;
    p->ERPAttributes.bShortPreambleOptionImplemented = TRUE;
    p->ERPAttributes.bPBCCOptionImplemented = FALSE;
    p->ERPAttributes.bChannelAgilityPresent = FALSE;
    p->ERPAttributes.uHRCCAModeSupported = DOT11_CCA_MODE_ED_and_CS;
    p->ERPAttributes.bERPPBCCOptionImplemented = FALSE;
    p->ERPAttributes.bDSSSOFDMOptionImplemented = FALSE;
    p->ERPAttributes.bShortSlotTimeOptionImplemented = TRUE;
    p->uNumberSupportedPowerLevels = 1;
    p->TxPowerLevels[0] = 100;      // mW
    p->uNumDataRateMappingEntries = WN_NUM_RATES;
    for (i = 0; i < WN_NUM_RATES; i++)
    {
        p->DataRateMappingEntries[i].ucDataRateIndex = s_abRates[i];
        p->DataRateMappingEntries[i].ucDataRateFlag = 0;
        p->DataRateMappingEntries[i].usDataRateValue = s_abRates[i];
        p->SupportedDataRatesValue.ucSupportedTxDataRatesValue[i] = s_abRates[i];
        p->SupportedDataRatesValue.ucSupportedRxDataRatesValue[i] = s_abRates[i];
    }
}

static void FillExtStaCapability(DOT11_EXTSTA_CAPABILITY *p)
{
    memset(p, 0, sizeof(*p));
    p->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p->Header.Revision = DOT11_EXTSTA_CAPABILITY_REVISION_1;
    p->Header.Size = sizeof(DOT11_EXTSTA_CAPABILITY);
    p->uScanSSIDListSize = WN_SCAN_SSID_MAX;
    p->uDesiredBSSIDListSize = WN_DESIRED_BSSID_MAX;
    p->uDesiredSSIDListSize = WN_DESIRED_SSID_MAX;
    p->uExcludedMacAddressListSize = WN_EXCLUDED_MAC_MAX;
    p->uPrivacyExemptionListSize = WN_PRIV_EXEMPT_MAX;
    p->uKeyMappingTableSize = BW_KEY_MAPPING_MAX;
    p->uDefaultKeyTableSize = WN_DEFAULT_KEY_MAX;
    p->uWEPKeyValueMaxLength = WN_WEP_KEY_MAX;
    p->uPMKIDCacheSize = WN_PMKID_MAX;
    p->uMaxNumPerSTADefaultKeyTables = 0;
}

static void FillExtStaAttributes(void)
{
    DOT11_EXTSTA_ATTRIBUTES *p = &s_ExtStaAttr;

    memset(p, 0, sizeof(*p));
    p->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p->Header.Revision = DOT11_EXTSTA_ATTRIBUTES_REVISION_1;
    p->Header.Size = sizeof(DOT11_EXTSTA_ATTRIBUTES);
    p->uScanSSIDListSize = WN_SCAN_SSID_MAX;
    p->uDesiredBSSIDListSize = WN_DESIRED_BSSID_MAX;
    p->uDesiredSSIDListSize = WN_DESIRED_SSID_MAX;
    p->uExcludedMacAddressListSize = WN_EXCLUDED_MAC_MAX;
    p->uPrivacyExemptionListSize = WN_PRIV_EXEMPT_MAX;
    p->uKeyMappingTableSize = BW_KEY_MAPPING_MAX;
    p->uDefaultKeyTableSize = WN_DEFAULT_KEY_MAX;
    p->uWEPKeyValueMaxLength = WN_WEP_KEY_MAX;
    p->uPMKIDCacheSize = WN_PMKID_MAX;
    p->uMaxNumPerSTADefaultKeyTables = 0;
    p->bStrictlyOrderedServiceClassImplemented = FALSE;
    p->ucSupportedQoSProtocolFlags = 0;
    p->bSafeModeImplemented = FALSE;
    p->uNumSupportedCountryOrRegionStrings = 0;
    p->pSupportedCountryOrRegionStrings = NULL;
    p->uInfraNumSupportedUcastAlgoPairs = WN_COUNT(s_aUcastPairs);
    p->pInfraSupportedUcastAlgoPairs = (PDOT11_AUTH_CIPHER_PAIR)s_aUcastPairs;
    p->uInfraNumSupportedMcastAlgoPairs = WN_COUNT(s_aMcastPairs);
    p->pInfraSupportedMcastAlgoPairs = (PDOT11_AUTH_CIPHER_PAIR)s_aMcastPairs;
    p->uAdhocNumSupportedUcastAlgoPairs = WN_COUNT(s_aAdhocPairs);
    p->pAdhocSupportedUcastAlgoPairs = (PDOT11_AUTH_CIPHER_PAIR)s_aAdhocPairs;
    p->uAdhocNumSupportedMcastAlgoPairs = WN_COUNT(s_aAdhocPairs);
    p->pAdhocSupportedMcastAlgoPairs = (PDOT11_AUTH_CIPHER_PAIR)s_aAdhocPairs;
}

static NDIS_STATUS SetAttributes(PBW_ADAPTER pAd, NDIS_HANDLE hMiniport)
{
    NDIS_MINIPORT_ADAPTER_ATTRIBUTES attr;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES *pReg = &attr.RegistrationAttributes;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES *pGen = &attr.GeneralAttributes;
    NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES *pWifi = &attr.Native_802_11_Attributes;
    NDIS_STATUS st;

    memset(&attr, 0, sizeof(attr));
    pReg->Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    pReg->Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    pReg->Header.Size = sizeof(NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES);
    pReg->MiniportAdapterContext = pAd;
    pReg->AttributeFlags = 0;
    pReg->CheckForHangTimeInSeconds = 0;
    pReg->InterfaceType = NdisInterfaceInternal;
    st = NdisMSetMiniportAttributes(hMiniport, &attr);
    if (st != NDIS_STATUS_SUCCESS)
    {
        BWERR((TEXT("BCMWLAN: registration attributes failed 0x%08x\r\n"), st));
        return st;
    }

    memset(&attr, 0, sizeof(attr));
    memset(&s_PnpCaps, 0, sizeof(s_PnpCaps));   // no wake-up
    pGen->Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    pGen->Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    pGen->Header.Size = sizeof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES);
    pGen->MediaType = NdisMediumNative802_11;
    pGen->PhysicalMediumType = NdisPhysicalMediumNative802_11;
    pGen->MtuSize = WN_NDIS_MTU;
    pGen->MaxXmitLinkSpeed = WN_LINK_SPEED;
    pGen->MaxRcvLinkSpeed = WN_LINK_SPEED;
    pGen->XmitLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    pGen->RcvLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    // As the CE Native Wi-Fi sample miniport (ar6k2_nwf) reports it: the
    // association state is reported through the DOT11 indications.
    pGen->MediaConnectState = MediaConnectStateConnected;
    pGen->MediaDuplexState = MediaDuplexStateFull;
    pGen->LookaheadSize = WN_NDIS_MTU;
    pGen->PowerManagementCapabilities = &s_PnpCaps;
    pGen->MacOptions = GetValue(OID_GEN_MAC_OPTIONS);
    pGen->SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
                                   NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
    pGen->MaxMulticastListSize = WN_MCAST_MAX;
    pGen->MacAddressLength = 6;
    memcpy(pGen->PermanentMacAddress, pAd->abMac, 6);
    memcpy(pGen->CurrentMacAddress, pAd->abMac, 6);
    pGen->RecvScaleCapabilities = NULL;
    pGen->AccessType = NET_IF_ACCESS_BROADCAST;
    pGen->DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    pGen->ConnectionType = NET_IF_CONNECTION_DEDICATED;
    pGen->IfType = IF_TYPE_IEEE80211;
    pGen->IfConnectorPresent = TRUE;
    pGen->SupportedStatistics = 0;
    pGen->DataBackFillSize = 0;
    pGen->ContextBackFillSize = 0;
    pGen->SupportedOidList = s_aSupportedOids;
    pGen->SupportedOidListLength = sizeof(s_aSupportedOids);
    st = NdisMSetMiniportAttributes(hMiniport, &attr);
    if (st != NDIS_STATUS_SUCCESS)
    {
        BWERR((TEXT("BCMWLAN: general attributes failed 0x%08x\r\n"), st));
        return st;
    }

    FillPhyAttributes();
    FillExtStaAttributes();
    memset(&attr, 0, sizeof(attr));
    pWifi->Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES;
    pWifi->Header.Revision = NDIS_MINIPORT_ADAPTER_802_11_ATTRIBUTES_REVISION_1;
    pWifi->Header.Size = sizeof(NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES);
    pWifi->OpModeCapability = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
    pWifi->NumOfTXBuffers = 4;
    pWifi->NumOfRXBuffers = WN_RX_BUFFERS;
    pWifi->MultiDomainCapabilityImplemented = FALSE;
    pWifi->NumSupportedPhys = 1;
    pWifi->SupportedPhyAttributes = &s_PhyAttr;
    pWifi->ExtSTAAttributes = &s_ExtStaAttr;
    st = NdisMSetMiniportAttributes(hMiniport, &attr);
    if (st != NDIS_STATUS_SUCCESS)
        BWERR((TEXT("BCMWLAN: Native 802.11 attributes failed 0x%08x\r\n"), st));
    return st;
}

//------------------------------------------------------------------------------
// OID_DOT11_ENUM_BSS_LIST: DOT11_BYTE_ARRAY of DOT11_BSS_ENTRY, each the
// fixed part followed by the beacon IEs, packed (no padding). Each entry is
// built in an aligned local and copied, because the 64-bit fields of a
// packed entry may be unaligned.
//------------------------------------------------------------------------------
static NDIS_STATUS EnumBss(PBW_ADAPTER pAd, PVOID pvBuf, ULONG cbBuf,
                               PULONG pcbWritten, PULONG pcbNeeded)
{
    PDOT11_BYTE_ARRAY pArr = (PDOT11_BYTE_ARRAY)pvBuf;
    const ULONG cbHead = FIELD_OFFSET(DOT11_BYTE_ARRAY, ucBuffer);
    const ULONG cbFixed = FIELD_OFFSET(DOT11_BSS_ENTRY, ucBuffer);
    DOT11_BSS_ENTRY entry;
    BW_BSS *pBss;
    UCHAR *p;
    ULONG cbLeft, cbEntry, cbTotal = 0, cbUsed = 0, n = 0, i;
    DWORD dwNow = GetTickCount();
    int iQuality;
    BOOL fFull = FALSE;

    if (cbBuf < cbHead)
    {
        *pcbNeeded = sizeof(DOT11_BYTE_ARRAY);
        return NDIS_STATUS_BUFFER_OVERFLOW;
    }
    memset(pArr, 0, cbHead);
    pArr->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pArr->Header.Revision = DOT11_BSS_ENTRY_BYTE_ARRAY_REVISION_1;
    pArr->Header.Size = sizeof(DOT11_BYTE_ARRAY);
    p = pArr->ucBuffer;
    cbLeft = cbBuf - cbHead;

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++)
    {
        pBss = &pAd->pBss[i];
        if (dwNow - pBss->dwLastSeen > BW_BSS_EXPIRE_MS)
            continue;
        cbEntry = cbFixed + pBss->cbIes;
        cbTotal += cbEntry;
        if (fFull || cbEntry > cbLeft)
        {
            fFull = TRUE;       // keep counting the total
            continue;
        }

        memset(&entry, 0, sizeof(entry));
        entry.uPhyId = 0;       // our one PHY (ERP)
        entry.PhySpecificInfo.uChCenterFrequency =
            ChanToMhz(pBss->bChan);
        memcpy(entry.dot11BSSID, pBss->abBssid, 6);
        entry.dot11BSSType = (pBss->wCapInfo & DOT11_CAPABILITY_INFO_IBSS) ?
                             dot11_BSS_type_independent : dot11_BSS_type_infrastructure;
        entry.lRSSI = pBss->iRssi;
        iQuality = 2 * (pBss->iRssi + 100);     // -100 dBm = 0, -50 dBm = 100
        entry.uLinkQuality = (ULONG)((iQuality < 0) ? 0 : (iQuality > 100) ? 100 : iQuality);
        entry.bInRegDomain = TRUE;
        entry.usBeaconPeriod = pBss->wBcnInt;
        entry.ullTimestamp = 0;
        entry.ullHostTimestamp = pBss->ullHostTime;
        entry.usCapabilityInformation = pBss->wCapInfo;
        entry.uBufferLength = pBss->cbIes;
        memcpy(p, &entry, cbFixed);
        memcpy(p + cbFixed, pBss->abIes, pBss->cbIes);
        p += cbEntry;
        cbLeft -= cbEntry;
        cbUsed += cbEntry;
        n++;
    }
    LeaveCriticalSection(&pAd->csBss);

    pArr->uNumOfBytes = cbUsed;
    pArr->uTotalNumOfBytes = cbTotal;
    *pcbWritten = cbHead + cbUsed;
    BWLOG((TEXT("BCMWLAN: BSS list: %u networks, %u of %u bytes\r\n"), n, cbUsed, cbTotal));
    if (cbUsed < cbTotal)
    {
        *pcbNeeded = cbHead + cbTotal;
        return NDIS_STATUS_BUFFER_OVERFLOW;
    }
    return NDIS_STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
// OID_DOT11_RESET_REQUEST (a method request: DOT11_RESET_REQUEST in,
// DOT11_STATUS_INDICATION out, same buffer). A link is ended first
// (disassociation indicated), then the request completes at once.
//------------------------------------------------------------------------------
static NDIS_STATUS ResetRequest(PBW_ADAPTER pAd, PVOID pvBuf, ULONG cbIn, ULONG cbOut,
                                    PULONG pcbRead, PULONG pcbWritten, PULONG pcbNeeded)
{
    DOT11_RESET_REQUEST req;
    PDOT11_STATUS_INDICATION pInd = (PDOT11_STATUS_INDICATION)pvBuf;

    if (cbOut < sizeof(DOT11_STATUS_INDICATION))
    {
        *pcbNeeded = sizeof(DOT11_STATUS_INDICATION);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    if (cbIn < sizeof(DOT11_RESET_REQUEST))
    {
        *pcbNeeded = sizeof(DOT11_RESET_REQUEST);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    memcpy(&req, pvBuf, sizeof(req));
    if (req.dot11ResetType < dot11_reset_type_phy || req.dot11ResetType > dot11_reset_type_phy_and_mac)
        return NDIS_STATUS_INVALID_DATA;

    BwConnRequest(pAd, BW_REQ_RESET);
    pAd->fPairKey = FALSE;
    if (req.bSetDefaultMIB)
    {
        SetDefaults();
    }
    BWLOG((TEXT("BCMWLAN: reset request type %u%s\r\n"), req.dot11ResetType,
              req.bSetDefaultMIB ? TEXT(", default MIB") : TEXT("")));

    pInd->uStatusType = DOT11_STATUS_RESET_CONFIRM;
    pInd->ndisStatus = NDIS_STATUS_SUCCESS;
    *pcbRead = sizeof(DOT11_RESET_REQUEST);
    *pcbWritten = sizeof(DOT11_STATUS_INDICATION);
    return NDIS_STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
// OID_DOT11_CONNECT_REQUEST: take the desired SSID and algorithms set
// before, indicate the connection start, then let the connection thread join
// (it makes the association and connection completion indications).
//------------------------------------------------------------------------------
static NDIS_STATUS ConnectRequest(PBW_ADAPTER pAd)
{
    DOT11_CONNECTION_START_PARAMETERS start;
    DOT11_CONNECTION_COMPLETION_PARAMETERS done;
    WCHAR szSsid[DOT11_SSID_MAX_LENGTH + 1];

    if (s_ulOpMode != DOT11_OPERATION_MODE_EXTENSIBLE_STATION ||
        GetValue(OID_DOT11_DESIRED_BSS_TYPE) != dot11_BSS_type_infrastructure)
    {
        BWERR((TEXT("BCMWLAN: connect request: only infrastructure networks\r\n")));
        return NDIS_STATUS_INVALID_STATE;
    }
    if (s_AuthAlgo == DOT11_AUTH_ALGO_80211_OPEN && s_UcastCipher != DOT11_CIPHER_ALGO_NONE)
    {
        // WEP pairs are advertised only for nwifi.dll (see s_aUcastPairs).
        BWERR((TEXT("BCMWLAN: connect request: WEP (cipher 0x%x) not supported\r\n"),
                  s_UcastCipher));
        return NDIS_STATUS_NOT_SUPPORTED;
    }

    pAd->cbDesiredSsid =(s_nSsidDesired > 0) ? s_ssidDesired.uSSIDLength : 0;
    memcpy(pAd->abDesiredSsid, s_ssidDesired.ucSSID, pAd->cbDesiredSsid);
    pAd->dwAuthAlgo = s_AuthAlgo;
    pAd->dwUcastCipher = s_UcastCipher;
    pAd->dwMcastCipher = s_McastCipher;
    SsidText(&s_ssidDesired, szSsid);
    BWLOG((TEXT("BCMWLAN: connect request: \"%s\", authentication %u, cipher 0x%x / 0x%x\r\n"),
              (s_nSsidDesired > 0) ? szSsid : L"", s_AuthAlgo, s_UcastCipher, s_McastCipher));

    memset(&start, 0, sizeof(start));
    start.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    start.Header.Revision = DOT11_CONNECTION_START_PARAMETERS_REVISION_1;
    start.Header.Size = sizeof(start);
    start.BSSType = dot11_BSS_type_infrastructure;
    pAd->fConnStarted = TRUE;
    BwNdisIndicate(pAd, NDIS_STATUS_DOT11_CONNECTION_START, NULL, &start, sizeof(start));

    if (!BwConnRequest(pAd, BW_REQ_CONNECT))
    {
        memset(&done, 0, sizeof(done));
        done.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        done.Header.Revision = DOT11_CONNECTION_COMPLETION_PARAMETERS_REVISION_1;
        done.Header.Size = sizeof(done);
        done.uStatus = DOT11_CONNECTION_STATUS_FAILURE;
        pAd->fConnStarted = FALSE;
        BwNdisIndicate(pAd, NDIS_STATUS_DOT11_CONNECTION_COMPLETION, NULL, &done, sizeof(done));
        BWERR((TEXT("BCMWLAN: connect request: radio not running\r\n")));
    }
    return NDIS_STATUS_SUCCESS;
}

// OID_DOT11_ENUM_ASSOCIATION_INFO: the AP while associated, else empty.
static NDIS_STATUS AssocInfo(PBW_ADAPTER pAd, PVOID pvBuf, ULONG cbBuf,
                                 PULONG pcbWritten, PULONG pcbNeeded)
{
    static DOT11_ASSOCIATION_INFO_EX info;
    static const UCHAR abRates[] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24,
                                     0x30, 0x48, 0x60, 0x6C };
    ULONG n = 0;
    DWORD dwUp;

    memset(&info, 0, sizeof(info));
    if (pAd->dwConnState == BW_CONN_RUN)
    {
        dwUp = GetTickCount() - pAd->dwAssocTick;
        memcpy(info.PeerMacAddress, pAd->abBssid, 6);
        memcpy(info.BSSID, pAd->abBssid, 6);
        info.usCapabilityInformation = pAd->wBssCapInfo;
        info.usListenInterval = WN_LISTEN_INTERVAL;
        memcpy(info.ucPeerSupportedRates, abRates, sizeof(abRates));
        info.usAssociationID = pAd->wAid;
        info.dot11AssociationState = dot11_assoc_state_auth_assoc;
        info.dot11PowerMode = dot11_power_mode_active;
        info.liAssociationUpTime.QuadPart = (LONGLONG)dwUp * 10000;    // 100 ns
        n = 1;
    }
    return WN_HDR_LIST(DOT11_ASSOCIATION_INFO_LIST, dot11AssocInfo,
                         DOT11_ASSOCIATION_INFO_LIST_REVISION_1, &info, n);
}

//------------------------------------------------------------------------------
// Query
//------------------------------------------------------------------------------
static NDIS_STATUS OidQuery(PBW_ADAPTER pAd, NDIS_OID Oid, PVOID pvBuf, ULONG cbBuf,
                                PULONG pcbWritten, PULONG pcbNeeded)
{
    WN_OID_VALUE *pVal;
    union
    {
        UCHAR                               ab[8];
        ULONG                               ul;
        USHORT                              us;
        BOOLEAN                             f;
        ULONG64                             ull;
        NDIS_STATISTICS_INFO                stats;
        DOT11_OPERATION_MODE_CAPABILITY     opcap;
        DOT11_CURRENT_OPERATION_MODE        opmode;
        DOT11_OPTIONAL_CAPABILITY           optcap;
        DOT11_CURRENT_OPTIONAL_CAPABILITY   curoptcap;
        DOT11_RATE_SET                      rates;
        DOT11_SUPPORTED_POWER_LEVELS        power;
        DOT11_SUPPORTED_DATA_RATES_VALUE_V2 datarates;
        DOT11_DATA_RATE_MAPPING_TABLE       ratemap;
        DOT11_EXTSTA_CAPABILITY             extsta;
        DOT11_STATISTICS                    dot11stats;
    } u;
    DOT11_PHY_TYPE phyType = dot11_phy_type_erp;
    DOT11_REG_DOMAIN_VALUE regDomain;
    DOT11_SUPPORTED_ANTENNA antenna;
    DOT11_DIVERSITY_SELECTION_RX diversity;
    ULONG ulPhyId;
    static const DOT11_MAC_ADDRESS bcast = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    DWORD i;

    pVal = FindValue(Oid);
    if (pVal != NULL)
    {
        if (pVal->cb == 1)
            u.f = (BOOLEAN)pVal->ulValue;
        else if (pVal->cb == 2)
            u.us = (USHORT)pVal->ulValue;
        else
            u.ul = pVal->ulValue;
        return WriteInfo(pvBuf, cbBuf, &u, pVal->cb, pcbWritten, pcbNeeded);
    }

    memset(&u, 0, sizeof(u));
    switch (Oid)
    {
    case OID_GEN_SUPPORTED_LIST:
        return WriteInfo(pvBuf, cbBuf, s_aSupportedOids, sizeof(s_aSupportedOids),
                             pcbWritten, pcbNeeded);

    case OID_GEN_VENDOR_DESCRIPTION:
        return WriteInfo(pvBuf, cbBuf, s_szVendor, sizeof(s_szVendor), pcbWritten, pcbNeeded);

    // Data frame counters (64-bit when the buffer allows)
    case OID_GEN_XMIT_OK:
    case OID_GEN_RCV_OK:
    case OID_GEN_XMIT_ERROR:
    case OID_GEN_RCV_ERROR:
    case OID_GEN_RCV_NO_BUFFER:
    case OID_GEN_RCV_CRC_ERROR:
        if (Oid == OID_GEN_XMIT_OK)
            u.ull = pAd->dwTxData;
        else if (Oid == OID_GEN_RCV_OK)
            u.ull = pAd->dwRxDataInd;
        else if (Oid == OID_GEN_XMIT_ERROR)
            u.ull = pAd->dwTxDataFail;
        else if (Oid == OID_GEN_RCV_CRC_ERROR)
            u.ull = pAd->dwRxBad;
        return WriteInfo(pvBuf, cbBuf, &u, (cbBuf >= sizeof(ULONG64)) ? sizeof(ULONG64) :
                             sizeof(ULONG), pcbWritten, pcbNeeded);

    case OID_GEN_STATISTICS:
        u.stats.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        u.stats.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
        u.stats.Header.Size = sizeof(NDIS_STATISTICS_INFO);
        return WriteInfo(pvBuf, cbBuf, &u.stats, sizeof(u.stats), pcbWritten, pcbNeeded);

    // Mandatory: the ExtSTA layer of nwifi.dll queries it after every reset
    // and stops its post-reset setup when it fails (then setting "exclude
    // unencrypted" fails and no connect request is ever sent). One PHY
    // (OID_DOT11_SUPPORTED_PHY_TYPES), so the structure as declared.
    case OID_DOT11_STATISTICS:
        u.dot11stats.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        u.dot11stats.Header.Revision = DOT11_STATISTICS_REVISION_1;
        u.dot11stats.Header.Size = sizeof(DOT11_STATISTICS);
        u.dot11stats.MacUcastCounters.ullReceivedFrameCount = pAd->dwRxDataInd;
        u.dot11stats.MacUcastCounters.ullTransmittedFrameCount = pAd->dwTxData;
        u.dot11stats.MacUcastCounters.ullTransmittedFailureFrameCount = pAd->dwTxDataFail;
        u.dot11stats.PhyCounters[0].ullTransmittedFrameCount = pAd->dwTxData;
        u.dot11stats.PhyCounters[0].ullFailedCount = pAd->dwTxDataFail;
        u.dot11stats.PhyCounters[0].ullReceivedFrameCount = pAd->dwRxFrames;
        u.dot11stats.PhyCounters[0].ullFCSErrorCount = pAd->dwRxBad;
        return WriteInfo(pvBuf, cbBuf, &u.dot11stats, sizeof(u.dot11stats),
                             pcbWritten, pcbNeeded);

    case OID_802_3_PERMANENT_ADDRESS:
    case OID_802_3_CURRENT_ADDRESS:
    case OID_DOT11_PERMANENT_ADDRESS:
    case OID_DOT11_CURRENT_ADDRESS:
    case OID_DOT11_MAC_ADDRESS:
    case OID_DOT11_STATION_ID:
        return WriteInfo(pvBuf, cbBuf, pAd->abMac, 6, pcbWritten, pcbNeeded);

    case OID_802_3_MULTICAST_LIST:
    case OID_DOT11_MULTICAST_LIST:
        return WriteInfo(pvBuf, cbBuf, s_abMcast, s_cbMcast, pcbWritten, pcbNeeded);

    case OID_PNP_QUERY_POWER:
        *pcbWritten = 0;
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_OPERATION_MODE_CAPABILITY:
        u.opcap.uMajorVersion = 2;
        u.opcap.uMinorVersion = 0;
        u.opcap.uNumOfTXBuffers = 4;
        u.opcap.uNumOfRXBuffers = WN_RX_BUFFERS;
        u.opcap.uOpModeCapability = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
        return WriteInfo(pvBuf, cbBuf, &u.opcap, sizeof(u.opcap), pcbWritten, pcbNeeded);

    case OID_DOT11_CURRENT_OPERATION_MODE:
        u.opmode.uCurrentOpMode = s_ulOpMode;
        return WriteInfo(pvBuf, cbBuf, &u.opmode, sizeof(u.opmode), pcbWritten, pcbNeeded);

    case OID_DOT11_OPTIONAL_CAPABILITY:
        return WriteInfo(pvBuf, cbBuf, &u.optcap, sizeof(u.optcap), pcbWritten, pcbNeeded);

    case OID_DOT11_CURRENT_OPTIONAL_CAPABILITY:
        return WriteInfo(pvBuf, cbBuf, &u.curoptcap, sizeof(u.curoptcap), pcbWritten, pcbNeeded);

    case OID_DOT11_OPERATIONAL_RATE_SET:
        u.rates.uRateSetLength = WN_NUM_RATES;
        memcpy(u.rates.ucRateSet, s_abRates, WN_NUM_RATES);
        return WriteInfo(pvBuf, cbBuf, &u.rates, sizeof(u.rates), pcbWritten, pcbNeeded);

    case OID_DOT11_SUPPORTED_PHY_TYPES:
        return WN_PLAIN_LIST(DOT11_SUPPORTED_PHY_TYPES, dot11PHYType, &phyType, 1);

    case OID_DOT11_SUPPORTED_POWER_LEVELS:
        u.power.uNumOfSupportedPowerLevels = 1;
        u.power.uTxPowerLevelValues[0] = 100;
        return WriteInfo(pvBuf, cbBuf, &u.power, sizeof(u.power), pcbWritten, pcbNeeded);

    case OID_DOT11_CURRENT_CHANNEL:
        u.ul = pAd->bBssChan;
        return WriteInfo(pvBuf, cbBuf, &u.ul, sizeof(ULONG), pcbWritten, pcbNeeded);

    case OID_DOT11_REG_DOMAINS_SUPPORT_VALUE:
        regDomain.uRegDomainsSupportIndex = 0;
        regDomain.uRegDomainsSupportValue = DOT11_REG_DOMAIN_ETSI;
        return WN_PLAIN_LIST(DOT11_REG_DOMAINS_SUPPORT_VALUE, dot11RegDomainValue, &regDomain, 1);

    case OID_DOT11_SUPPORTED_TX_ANTENNA:
    case OID_DOT11_SUPPORTED_RX_ANTENNA:
        memset(&antenna, 0, sizeof(antenna));
        antenna.uAntennaListIndex = 1;
        antenna.bSupportedAntenna = TRUE;
        return WN_PLAIN_LIST(DOT11_SUPPORTED_ANTENNA_LIST, dot11SupportedAntenna, &antenna, 1);

    case OID_DOT11_DIVERSITY_SELECTION_RX:
        memset(&diversity, 0, sizeof(diversity));
        diversity.uAntennaListIndex = 1;
        diversity.bDiversitySelectionRX = TRUE;
        return WN_PLAIN_LIST(DOT11_DIVERSITY_SELECTION_RX_LIST, dot11DiversitySelectionRx,
                               &diversity, 1);

    case OID_DOT11_SUPPORTED_DATA_RATES_VALUE:
        memcpy(u.datarates.ucSupportedTxDataRatesValue, s_abRates, WN_NUM_RATES);
        memcpy(u.datarates.ucSupportedRxDataRatesValue, s_abRates, WN_NUM_RATES);
        return WriteInfo(pvBuf, cbBuf, &u.datarates, sizeof(u.datarates), pcbWritten, pcbNeeded);

    case OID_DOT11_DATA_RATE_MAPPING_TABLE:
        u.ratemap.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        u.ratemap.Header.Revision = DOT11_DATA_RATE_MAPPING_TABLE_REVISION_1;
        u.ratemap.Header.Size = sizeof(DOT11_DATA_RATE_MAPPING_TABLE);
        u.ratemap.uDataRateMappingLength = WN_NUM_RATES;
        for (i = 0; i < WN_NUM_RATES; i++)
        {
            u.ratemap.DataRateMappingEntries[i].ucDataRateIndex = s_abRates[i];
            u.ratemap.DataRateMappingEntries[i].usDataRateValue = s_abRates[i];
        }
        return WriteInfo(pvBuf, cbBuf, &u.ratemap, sizeof(u.ratemap), pcbWritten, pcbNeeded);

    case OID_DOT11_EXTSTA_CAPABILITY:
        FillExtStaCapability(&u.extsta);
        return WriteInfo(pvBuf, cbBuf, &u.extsta, sizeof(u.extsta), pcbWritten, pcbNeeded);

    case OID_DOT11_ENUM_BSS_LIST:
        return EnumBss(pAd, pvBuf, cbBuf, pcbWritten, pcbNeeded);

    case OID_DOT11_DESIRED_SSID_LIST:
        return WN_HDR_LIST(DOT11_SSID_LIST, SSIDs, DOT11_SSID_LIST_REVISION_1,
                             &s_ssidDesired, s_nSsidDesired);

    case OID_DOT11_DESIRED_BSSID_LIST:
        return WN_HDR_LIST(DOT11_BSSID_LIST, BSSIDs, DOT11_BSSID_LIST_REVISION_1, bcast, 1);

    case OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST:
        return WN_HDR_LIST(DOT11_MAC_ADDRESS_LIST, MacAddrs, DOT11_MAC_ADDRESS_LIST_REVISION_1,
                             NULL, 0);

    case OID_DOT11_ENABLED_AUTHENTICATION_ALGORITHM:
        return WN_HDR_LIST(DOT11_AUTH_ALGORITHM_LIST, AlgorithmIds,
                             DOT11_AUTH_ALGORITHM_LIST_REVISION_1, &s_AuthAlgo, 1);

    case OID_DOT11_ENABLED_UNICAST_CIPHER_ALGORITHM:
        return WN_HDR_LIST(DOT11_CIPHER_ALGORITHM_LIST, AlgorithmIds,
                             DOT11_CIPHER_ALGORITHM_LIST_REVISION_1, &s_UcastCipher, 1);

    case OID_DOT11_ENABLED_MULTICAST_CIPHER_ALGORITHM:
        return WN_HDR_LIST(DOT11_CIPHER_ALGORITHM_LIST, AlgorithmIds,
                             DOT11_CIPHER_ALGORITHM_LIST_REVISION_1, &s_McastCipher, 1);

    case OID_DOT11_SUPPORTED_UNICAST_ALGORITHM_PAIR:
        return WN_HDR_LIST(DOT11_AUTH_CIPHER_PAIR_LIST, AuthCipherPairs,
                             DOT11_AUTH_CIPHER_PAIR_LIST_REVISION_1,
                             s_aUcastPairs, WN_COUNT(s_aUcastPairs));

    case OID_DOT11_SUPPORTED_MULTICAST_ALGORITHM_PAIR:
        return WN_HDR_LIST(DOT11_AUTH_CIPHER_PAIR_LIST, AuthCipherPairs,
                             DOT11_AUTH_CIPHER_PAIR_LIST_REVISION_1,
                             s_aMcastPairs, WN_COUNT(s_aMcastPairs));

    case OID_DOT11_ENUM_ASSOCIATION_INFO:
        return AssocInfo(pAd, pvBuf, cbBuf, pcbWritten, pcbNeeded);

    case OID_DOT11_PMKID_LIST:
        return WN_HDR_LIST(DOT11_PMKID_LIST, PMKIDs, DOT11_PMKID_LIST_REVISION_1, NULL, 0);

    case OID_DOT11_SUPPORTED_COUNTRY_OR_REGION_STRING:
        return WN_HDR_LIST(DOT11_COUNTRY_OR_REGION_STRING_LIST, CountryOrRegionStrings,
                             DOT11_COUNTRY_OR_REGION_STRING_LIST_REVISION_1, NULL, 0);

    case OID_DOT11_DESIRED_PHY_LIST:
        ulPhyId = DOT11_PHY_ID_ANY;
        return WN_HDR_LIST(DOT11_PHY_ID_LIST, dot11PhyId, DOT11_PHY_ID_LIST_REVISION_1,
                             &ulPhyId, 1);

    case OID_DOT11_ACTIVE_PHY_LIST:
        ulPhyId = 0;
        return WN_HDR_LIST(DOT11_PHY_ID_LIST, dot11PhyId, DOT11_PHY_ID_LIST_REVISION_1,
                             &ulPhyId, 1);
    }
    return NDIS_STATUS_NOT_SUPPORTED;
}

//------------------------------------------------------------------------------
// Keys from the OS (WPA2 handshake): CCMP only, installed in the chip by
// BwWlSetKey (wl.c).
//------------------------------------------------------------------------------

// CCMP key material: the 16-byte key itself, or a DOT11_KEY_ALGO_CCMP
// (initial packet number, key length, key), which is the form Microsoft's
// rtlnwifi.lib accepts for CCMP. NULL if neither.
static const UCHAR *CcmpKey(const UCHAR *pb, ULONG cb)
{
    ULONG cbKey;

    if (cb == BW_KEY_LEN)
        return pb;
    if (cb >= FIELD_OFFSET(DOT11_KEY_ALGO_CCMP, ucCCMPKey) + BW_KEY_LEN)
    {
        memcpy(&cbKey, pb + FIELD_OFFSET(DOT11_KEY_ALGO_CCMP, ulCCMPKeyLength), sizeof(cbKey));
        if (cbKey == BW_KEY_LEN)
            return pb + FIELD_OFFSET(DOT11_KEY_ALGO_CCMP, ucCCMPKey);
    }
    return NULL;
}

// OID_DOT11_CIPHER_KEY_MAPPING_KEY: a DOT11_BYTE_ARRAY of packed
// DOT11_CIPHER_KEY_MAPPING_KEY_VALUEs (the pairwise key of the AP).
static NDIS_STATUS SetKeyMapping(PBW_ADAPTER pAd, PVOID pvBuf, ULONG cbBuf, PULONG pcbNeeded)
{
    PDOT11_BYTE_ARRAY pArr = (PDOT11_BYTE_ARRAY)pvBuf;
    DOT11_CIPHER_KEY_MAPPING_KEY_VALUE kv;
    const ULONG cbFixed = FIELD_OFFSET(DOT11_CIPHER_KEY_MAPPING_KEY_VALUE, ucKey);
    const UCHAR *p, *pKey;
    ULONG cbLeft, cbEntry;
    TCHAR szMac[20];

    if (cbBuf < FIELD_OFFSET(DOT11_BYTE_ARRAY, ucBuffer) ||
        cbBuf < FIELD_OFFSET(DOT11_BYTE_ARRAY, ucBuffer) + pArr->uNumOfBytes)
    {
        *pcbNeeded = FIELD_OFFSET(DOT11_BYTE_ARRAY, ucBuffer) +
                     ((cbBuf >= FIELD_OFFSET(DOT11_BYTE_ARRAY, ucBuffer)) ? pArr->uNumOfBytes : 0);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    p = pArr->ucBuffer;
    cbLeft = pArr->uNumOfBytes;
    while (cbLeft >= cbFixed)
    {
        memcpy(&kv, p, cbFixed);
        cbEntry = cbFixed + kv.usKeyLength;
        if (cbEntry > cbLeft)
            return NDIS_STATUS_INVALID_DATA;
        BwFormatMac(kv.PeerMacAddr, szMac);
        BWLOG((TEXT("BCMWLAN: key mapping key: %s, algorithm 0x%x, direction %u, %s, %u bytes of key material\r\n"),
                  szMac, kv.AlgorithmId, kv.Direction, kv.bDelete ? TEXT("delete") : TEXT("set"),
                  kv.usKeyLength));
        if (kv.bDelete)
        {
            BwWlSetKey(pAd, BW_KEY_PAIR_SLOT, kv.PeerMacAddr, NULL);
        }
        else if (kv.AlgorithmId != DOT11_CIPHER_ALGO_CCMP ||
                 (pKey = CcmpKey(p + cbFixed, kv.usKeyLength)) == NULL)
        {
            BWERR((TEXT("BCMWLAN: key mapping key refused (CCMP only)\r\n")));
            return NDIS_STATUS_NOT_SUPPORTED;
        }
        else if (!BwWlSetKey(pAd, BW_KEY_PAIR_SLOT, kv.PeerMacAddr, pKey))
        {
            return NDIS_STATUS_FAILURE;
        }
        p += cbEntry;
        cbLeft -= cbEntry;
    }
    return (cbLeft == 0) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_INVALID_DATA;
}

// OID_DOT11_CIPHER_DEFAULT_KEY: a group key (key index 1-3 for WPA2).
static NDIS_STATUS SetDefaultKey(PBW_ADAPTER pAd, PVOID pvBuf, ULONG cbBuf, PULONG pcbNeeded)
{
    DOT11_CIPHER_DEFAULT_KEY_VALUE kv;
    const ULONG cbFixed = FIELD_OFFSET(DOT11_CIPHER_DEFAULT_KEY_VALUE, ucKey);
    const UCHAR *pKey;

    if (cbBuf < cbFixed)
    {
        *pcbNeeded = sizeof(DOT11_CIPHER_DEFAULT_KEY_VALUE);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    memcpy(&kv, pvBuf, cbFixed);
    if (cbBuf < cbFixed + kv.usKeyLength)
    {
        *pcbNeeded = cbFixed + kv.usKeyLength;
        return NDIS_STATUS_INVALID_LENGTH;
    }
    BWLOG((TEXT("BCMWLAN: default key %u: algorithm 0x%x, %s%s, %u bytes of key material\r\n"),
              kv.uKeyIndex, kv.AlgorithmId, kv.bDelete ? TEXT("delete") : TEXT("set"),
              kv.bStatic ? TEXT(" static") : TEXT(""), kv.usKeyLength));
    if (kv.uKeyIndex >= BW_KEY_GROUP_MAX)
        return NDIS_STATUS_INVALID_DATA;
    if (kv.bDelete)
    {
        BwWlSetKey(pAd, kv.uKeyIndex, NULL, NULL);
        return NDIS_STATUS_SUCCESS;
    }
    pKey = (kv.AlgorithmId == DOT11_CIPHER_ALGO_CCMP) ?
           CcmpKey((const UCHAR *)pvBuf + cbFixed, kv.usKeyLength) : NULL;
    if (pKey == NULL)
    {
        BWERR((TEXT("BCMWLAN: default key refused (CCMP only)\r\n")));
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    return BwWlSetKey(pAd, kv.uKeyIndex, NULL, pKey) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE;
}

//------------------------------------------------------------------------------
// Set
//------------------------------------------------------------------------------
static NDIS_STATUS OidSet(PBW_ADAPTER pAd, PNDIS_OID_REQUEST pReq, NDIS_OID Oid,
                              PVOID pvBuf, ULONG cbBuf, PULONG pcbRead, PULONG pcbNeeded)
{
    WN_OID_VALUE *pVal;
    PDOT11_CURRENT_OPERATION_MODE pMode;
    PDOT11_SSID_LIST pSsids;
    PDOT11_AUTH_ALGORITHM_LIST pAuth;
    PDOT11_CIPHER_ALGORITHM_LIST pCipher;
    PDOT11_PRIVACY_EXEMPTION_LIST pExempt;
    ULONG ulWritten = 0;
    WCHAR szSsid[DOT11_SSID_MAX_LENGTH + 1];

    pVal = FindValue(Oid);
    if (pVal != NULL)
    {
        if (!pVal->fSettable)
            return NDIS_STATUS_NOT_SUPPORTED;
        if (cbBuf < pVal->cb)
        {
            *pcbNeeded = pVal->cb;
            return NDIS_STATUS_INVALID_LENGTH;
        }
        if (pVal->cb == 1)
            pVal->ulValue = *(BOOLEAN *)pvBuf;
        else if (pVal->cb == 2)
            pVal->ulValue = *(USHORT *)pvBuf;
        else
            pVal->ulValue = *(ULONG *)pvBuf;
        *pcbRead = pVal->cb;
        return NDIS_STATUS_SUCCESS;
    }

    *pcbRead = cbBuf;
    switch (Oid)
    {
    case OID_802_3_MULTICAST_LIST:
    case OID_DOT11_MULTICAST_LIST:
        if ((cbBuf % 6) != 0 || cbBuf > sizeof(s_abMcast))
            return NDIS_STATUS_MULTICAST_FULL;
        memcpy(s_abMcast, pvBuf, cbBuf);
        s_cbMcast = cbBuf;
        return NDIS_STATUS_SUCCESS;

    case OID_PNP_SET_POWER:
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_CURRENT_OPERATION_MODE:
        if (cbBuf < sizeof(DOT11_CURRENT_OPERATION_MODE))
        {
            *pcbNeeded = sizeof(DOT11_CURRENT_OPERATION_MODE);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        pMode = (PDOT11_CURRENT_OPERATION_MODE)pvBuf;
        if (pMode->uCurrentOpMode != DOT11_OPERATION_MODE_EXTENSIBLE_STATION)
            return NDIS_STATUS_INVALID_DATA;
        s_ulOpMode = pMode->uCurrentOpMode;
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_SCAN_REQUEST:
        s_dwScanRequests++;
        if (!BwConnRequestScan(pAd, pReq->RequestId))
        {
            BWERR((TEXT("BCMWLAN: scan request %u refused (one is running)\r\n"),
                      s_dwScanRequests));
            return NDIS_STATUS_DOT11_MEDIA_IN_USE;
        }
        BWLOG((TEXT("BCMWLAN: scan request %u (%u bytes)\r\n"), s_dwScanRequests, cbBuf));
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_FLUSH_BSS_LIST:
        BwWlFlushBss(pAd);
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_DESIRED_SSID_LIST:
        pSsids = (PDOT11_SSID_LIST)pvBuf;
        if (cbBuf < FIELD_OFFSET(DOT11_SSID_LIST, SSIDs))
        {
            *pcbNeeded = sizeof(DOT11_SSID_LIST);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        if (pSsids->uNumOfEntries > WN_DESIRED_SSID_MAX)
            return NDIS_STATUS_INVALID_LENGTH;
        if (pSsids->uNumOfEntries == 1)
        {
            if (cbBuf < sizeof(DOT11_SSID_LIST))
            {
                *pcbNeeded = sizeof(DOT11_SSID_LIST);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            s_ssidDesired = pSsids->SSIDs[0];
            if (s_ssidDesired.uSSIDLength > DOT11_SSID_MAX_LENGTH)
                s_ssidDesired.uSSIDLength = DOT11_SSID_MAX_LENGTH;
            SsidText(&s_ssidDesired, szSsid);
            BWLOG((TEXT("BCMWLAN: desired SSID \"%s\"\r\n"), szSsid));
        }
        s_nSsidDesired = pSsids->uNumOfEntries;
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_ENABLED_AUTHENTICATION_ALGORITHM:
        pAuth = (PDOT11_AUTH_ALGORITHM_LIST)pvBuf;
        if (cbBuf < sizeof(DOT11_AUTH_ALGORITHM_LIST) || pAuth->uNumOfEntries < 1)
        {
            *pcbNeeded = sizeof(DOT11_AUTH_ALGORITHM_LIST);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        s_AuthAlgo = pAuth->AlgorithmIds[0];
        BWLOG((TEXT("BCMWLAN: authentication algorithm %u\r\n"), s_AuthAlgo));
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_ENABLED_UNICAST_CIPHER_ALGORITHM:
    case OID_DOT11_ENABLED_MULTICAST_CIPHER_ALGORITHM:
        pCipher = (PDOT11_CIPHER_ALGORITHM_LIST)pvBuf;
        if (cbBuf < sizeof(DOT11_CIPHER_ALGORITHM_LIST) || pCipher->uNumOfEntries < 1)
        {
            *pcbNeeded = sizeof(DOT11_CIPHER_ALGORITHM_LIST);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        if (Oid == OID_DOT11_ENABLED_UNICAST_CIPHER_ALGORITHM)
            s_UcastCipher = pCipher->AlgorithmIds[0];
        else
            s_McastCipher = pCipher->AlgorithmIds[0];
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_RESET_REQUEST:
        return ResetRequest(pAd, pvBuf, cbBuf, cbBuf, pcbRead, &ulWritten, pcbNeeded);

    case OID_DOT11_CONNECT_REQUEST:
        return ConnectRequest(pAd);

    case OID_DOT11_DISCONNECT_REQUEST:
        BWLOG((TEXT("BCMWLAN: disconnect request\r\n")));
        BwConnRequest(pAd, BW_REQ_DISCONNECT);
        return NDIS_STATUS_SUCCESS;

    case OID_DOT11_CIPHER_KEY_MAPPING_KEY:
        return SetKeyMapping(pAd, pvBuf, cbBuf, pcbNeeded);

    case OID_DOT11_CIPHER_DEFAULT_KEY:
        return SetDefaultKey(pAd, pvBuf, cbBuf, pcbNeeded);

    case OID_DOT11_PRIVACY_EXEMPTION_LIST:
        pExempt = (PDOT11_PRIVACY_EXEMPTION_LIST)pvBuf;
        if (cbBuf < FIELD_OFFSET(DOT11_PRIVACY_EXEMPTION_LIST, PrivacyExemptionEntries) ||
            cbBuf < FIELD_OFFSET(DOT11_PRIVACY_EXEMPTION_LIST, PrivacyExemptionEntries) +
                    pExempt->uNumOfEntries * sizeof(DOT11_PRIVACY_EXEMPTION))
        {
            *pcbNeeded = sizeof(DOT11_PRIVACY_EXEMPTION_LIST);
            return NDIS_STATUS_INVALID_LENGTH;
        }
                return NDIS_STATUS_SUCCESS;

    // Accepted and ignored: lists and settings of the auto-configured PHY.
    case OID_DOT11_IBSS_PARAMS:
    case OID_DOT11_PMKID_LIST:
    case OID_DOT11_PORT_STATE_NOTIFICATION:
    case OID_DOT11_DESIRED_COUNTRY_OR_REGION_STRING:
    case OID_DOT11_OPERATIONAL_RATE_SET:
    case OID_DOT11_CURRENT_OPTIONAL_CAPABILITY:
    case OID_DOT11_CURRENT_CHANNEL:
    case OID_DOT11_DESIRED_BSSID_LIST:
    case OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST:
    case OID_DOT11_DESIRED_PHY_LIST:
        return NDIS_STATUS_SUCCESS;
    }

    // Anything else: accepted (logged by the caller), so the OS sees which
    // sets it relies on.
    return NDIS_STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
// Miniport handlers
//------------------------------------------------------------------------------
static NDIS_STATUS MpOidRequest(NDIS_HANDLE hContext, PNDIS_OID_REQUEST pReq)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)hContext;
    NDIS_STATUS st;
    NDIS_OID Oid;
    ULONG cbIn = 0, cbDone = 0, cbNeeded = 0, cbRead = 0;
    UCHAR bType;

    switch (pReq->RequestType)
    {
    case NdisRequestQueryInformation:
    case NdisRequestQueryStatistics:
        bType = 0;
        Oid = pReq->DATA.QUERY_INFORMATION.Oid;
        cbIn = pReq->DATA.QUERY_INFORMATION.InformationBufferLength;
        st = OidQuery(pAd, Oid, pReq->DATA.QUERY_INFORMATION.InformationBuffer, cbIn,
                          &cbDone, &cbNeeded);
        pReq->DATA.QUERY_INFORMATION.BytesWritten = cbDone;
        pReq->DATA.QUERY_INFORMATION.BytesNeeded = cbNeeded;
        break;

    case NdisRequestSetInformation:
        bType = 1;
        Oid = pReq->DATA.SET_INFORMATION.Oid;
        cbIn = pReq->DATA.SET_INFORMATION.InformationBufferLength;
        st = OidSet(pAd, pReq, Oid, pReq->DATA.SET_INFORMATION.InformationBuffer, cbIn,
                        &cbDone, &cbNeeded);
        pReq->DATA.SET_INFORMATION.BytesRead = cbDone;
        pReq->DATA.SET_INFORMATION.BytesNeeded = cbNeeded;
        break;

    case NdisRequestMethod:
        bType = 2;
        Oid = pReq->DATA.METHOD_INFORMATION.Oid;
        cbIn = pReq->DATA.METHOD_INFORMATION.InputBufferLength;
        if (Oid == OID_DOT11_RESET_REQUEST)
            st = ResetRequest(pAd, pReq->DATA.METHOD_INFORMATION.InformationBuffer, cbIn,
                                  pReq->DATA.METHOD_INFORMATION.OutputBufferLength,
                                  &cbRead, &cbDone, &cbNeeded);
        else if (Oid == OID_DOT11_ENUM_BSS_LIST)
            st = EnumBss(pAd, pReq->DATA.METHOD_INFORMATION.InformationBuffer,
                             pReq->DATA.METHOD_INFORMATION.OutputBufferLength,
                             &cbDone, &cbNeeded);
        else
            st = NDIS_STATUS_NOT_SUPPORTED;
        pReq->DATA.METHOD_INFORMATION.BytesRead = cbRead;
        pReq->DATA.METHOD_INFORMATION.BytesWritten = cbDone;
        pReq->DATA.METHOD_INFORMATION.BytesNeeded = cbNeeded;
        break;

    default:
        BWERR((TEXT("BCMWLAN: OID request type %u not supported\r\n"), pReq->RequestType));
        return NDIS_STATUS_NOT_SUPPORTED;
    }

    LogOid(bType, Oid, cbIn, st, cbDone, cbNeeded);
    return st;
}

static VOID MpCancelOidRequest(NDIS_HANDLE hContext, PVOID pvRequestId)
{
    // Requests are never pended.
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pvRequestId);
}

// Log a data frame (the first WN_DATA_LOG_MAX each way): length, the
// addresses that matter and the LLC/SNAP EtherType.
static void LogData(LPCTSTR pszDir, DWORD dwNum, const UCHAR *pWh, DWORD cb, DWORD cbHdr,
                        const UCHAR *pPeer, int iRssi)
{
    TCHAR szPeer[20];
    DWORD dwType = 0;

    BwFormatMac(pPeer, szPeer);
    if (cb >= cbHdr + 8 && pWh[cbHdr] == 0xAA && pWh[cbHdr + 1] == 0xAA)
        dwType = (pWh[cbHdr + 6] << 8) | pWh[cbHdr + 7];
    BWLOG((TEXT("BCMWLAN: %s data %u: %u bytes, fc 0x%02x%02x, %s, EtherType 0x%04x, %d dBm\r\n"),
              pszDir, dwNum, cb, pWh[0], pWh[1], szPeer, dwType, iRssi));
}

// An 802.11 data frame from the OS (24 byte header: receiver, us, destination;
// then LLC/SNAP) to the Ethernet frame the firmware takes.
static BOOL SendDataFrame(PBW_ADAPTER pAd, const UCHAR *pWh, DWORD cb)
{
    static const UCHAR abSnap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    UCHAR abEth[14];
    const UCHAR *pBody;
    DWORD cbHdr = 24, cbBody;
    BOOL fSent;

    if (pWh[0] & 0x80)
        cbHdr += 2;                             // QoS control
    if (cb <= cbHdr)
        return FALSE;
    pBody = pWh + cbHdr;
    cbBody = cb - cbHdr;
    memcpy(abEth, (pWh[1] & 0x01) ? pWh + 16 : pWh + 4, 6);
    memcpy(abEth + 6, pWh + 10, 6);
    if (cbBody >= 8 && memcmp(pBody, abSnap, 6) == 0)
    {
        abEth[12] = pBody[6];
        abEth[13] = pBody[7];
        pBody += 8;
        cbBody -= 8;
        if (abEth[12] == 0x88 && abEth[13] == 0x8E)
            pAd->fEapolSent = TRUE;
    }
    else
    {
        abEth[12] = (UCHAR)(cbBody >> 8);       // 802.3: length, LLC
        abEth[13] = (UCHAR)cbBody;
    }
    fSent = BwChipSendFrame(pAd, abEth, 14, pBody, cbBody);
    if (fSent)
        pAd->dwTxData++;
    return fSent;
}

static VOID MpSendNbls(NDIS_HANDLE hContext, PNET_BUFFER_LIST pNbls,
                           NDIS_PORT_NUMBER PortNumber, ULONG ulSendFlags)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)hContext;
    PNET_BUFFER_LIST pNbl;
    PNET_BUFFER pNb;
    PDOT11_EXTSTA_SEND_CONTEXT pCtx;
    NDIS_STATUS st;
    ULONG cb;
    USHORT usExempt;
    BOOL fEncrypt, fNoKey;
    UCHAR *pFrame;
    UCHAR abFrame[BW_FRAME_MAX];

    UNREFERENCED_PARAMETER(PortNumber);

    for (pNbl = pNbls; pNbl != NULL; pNbl = NET_BUFFER_LIST_NEXT_NBL(pNbl))
    {
        // The firmware encrypts everything once it has the pairwise key. Before
        // that, only exempt frames (the handshake) may go out on a protected
        // link.
        pCtx = (PDOT11_EXTSTA_SEND_CONTEXT)NET_BUFFER_LIST_INFO(pNbl, MediaSpecificInformation);
        usExempt = (pCtx != NULL) ? pCtx->usExemptionActionType : DOT11_EXEMPT_NO_EXEMPTION;
        fEncrypt = pAd->fPairKey;
        fNoKey = FALSE;

        st = NDIS_STATUS_SUCCESS;
        if (pAd->fPaused || !pAd->fMiniportActive)
        {
            st = NDIS_STATUS_PAUSED;
        }
        else if (pAd->dwConnState != BW_CONN_RUN)
        {
            st = NDIS_STATUS_MEDIA_DISCONNECTED;
            if (s_dwSendsDropped++ == 0)
                BWERR((TEXT("BCMWLAN: send while not associated, frames dropped\r\n")));
        }
        else if (!fEncrypt && usExempt == DOT11_EXEMPT_NO_EXEMPTION &&
                 pAd->dwUcastCipher != DOT11_CIPHER_ALGO_NONE)
        {
            st = NDIS_STATUS_FAILURE;
            fNoKey = TRUE;
            if (pAd->dwTxNoKey++ == 0)
                BWERR((TEXT("BCMWLAN: send before the pairwise key is set, frames dropped\r\n")));
        }
        for (pNb = NET_BUFFER_LIST_FIRST_NB(pNbl); pNb != NULL && st == NDIS_STATUS_SUCCESS;
             pNb = NET_BUFFER_NEXT_NB(pNb))
        {
            cb = NET_BUFFER_DATA_LENGTH(pNb);
            if (cb < 24 || cb > BW_FRAME_MAX)
            {
                st = NDIS_STATUS_INVALID_LENGTH;
                break;
            }
            // The frame itself if contiguous, else copied into abFrame
            pFrame = (UCHAR *)NdisGetDataBuffer(pNb, cb, abFrame, 1, 0);
            if (pFrame == NULL)
            {
                st = NDIS_STATUS_FAILURE;
                break;
            }
            if (pAd->dwTxData < WN_DATA_LOG_MAX)
                LogData(TEXT("TX"), pAd->dwTxData + 1, pFrame, cb, 24, pFrame + 16, 0);
            if (!SendDataFrame(pAd, pFrame, cb))
                st = NDIS_STATUS_FAILURE;
        }
        if (st != NDIS_STATUS_SUCCESS && st != NDIS_STATUS_PAUSED &&
            st != NDIS_STATUS_MEDIA_DISCONNECTED && !fNoKey)
            pAd->dwTxDataFail++;
        NET_BUFFER_LIST_STATUS(pNbl) = st;
    }
    NdisMSendNetBufferListsComplete(pAd->hMiniport, pNbls,
                                    (ulSendFlags & NDIS_SEND_FLAGS_DISPATCH_LEVEL) ?
                                    NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
}

static VOID MpCancelSend(NDIS_HANDLE hContext, PVOID pvCancelId)
{
    // Sends are never queued.
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pvCancelId);
}

static VOID MpReturnNbls(NDIS_HANDLE hContext, PNET_BUFFER_LIST pNbls, ULONG ulFlags)
{
    // Receives are indicated with NDIS_RECEIVE_FLAGS_RESOURCES: never returned.
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pNbls);
    UNREFERENCED_PARAMETER(ulFlags);
}

static NDIS_STATUS MpPause(NDIS_HANDLE hContext, PNDIS_MINIPORT_PAUSE_PARAMETERS pParams)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)hContext;

    UNREFERENCED_PARAMETER(pParams);
    // No receive indication runs once csNdis is ours; sends complete inline.
    EnterCriticalSection(&pAd->csNdis);
    pAd->fPaused = TRUE;
    LeaveCriticalSection(&pAd->csNdis);
    BWLOG((TEXT("BCMWLAN: miniport pause\r\n")));
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MpRestart(NDIS_HANDLE hContext, PNDIS_MINIPORT_RESTART_PARAMETERS pParams)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)hContext;

    UNREFERENCED_PARAMETER(pParams);
    EnterCriticalSection(&pAd->csNdis);
    pAd->fPaused = FALSE;
    LeaveCriticalSection(&pAd->csNdis);
    BWLOG((TEXT("BCMWLAN: miniport restart\r\n")));
    return NDIS_STATUS_SUCCESS;
}

static VOID MpPnPEvent(NDIS_HANDLE hContext, PNET_DEVICE_PNP_EVENT pEvent)
{
    UNREFERENCED_PARAMETER(hContext);
    BWLOG((TEXT("BCMWLAN: PnP event %u\r\n"), pEvent->DevicePnPEvent));
}

static VOID MpShutdown(NDIS_HANDLE hContext, NDIS_SHUTDOWN_ACTION Action)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(Action);
}

static NDIS_STATUS MpReset(NDIS_HANDLE hContext, PBOOLEAN pfAddressingReset)
{
    UNREFERENCED_PARAMETER(hContext);
    *pfAddressingReset = FALSE;
    return NDIS_STATUS_SUCCESS;
}

// The receive indication resources: an NBL pool, one NBL with its
// NET_BUFFER, and an MDL over a frame buffer.
static void RxResFree(PBW_ADAPTER pAd)
{
    if (pAd->pRxNbl != NULL)
        NdisFreeNetBufferList((PNET_BUFFER_LIST)pAd->pRxNbl);
    if (pAd->pRxMdl != NULL)
        NdisFreeMdl((PMDL)pAd->pRxMdl);
    if (pAd->hNblPool != NULL)
        NdisFreeNetBufferListPool(pAd->hNblPool);
    if (pAd->pRxFrame != NULL)
        LocalFree(pAd->pRxFrame);
    pAd->pRxNbl = NULL;
    pAd->pRxMdl = NULL;
    pAd->hNblPool = NULL;
    pAd->pRxFrame = NULL;
}

static BOOL RxResAlloc(PBW_ADAPTER pAd, NDIS_HANDLE hMiniport)
{
    NET_BUFFER_LIST_POOL_PARAMETERS pp;

    memset(&pp, 0, sizeof(pp));
    pp.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pp.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.Header.Size = sizeof(pp);
    pp.ProtocolId = 0;                      // NDIS_PROTOCOL_ID_DEFAULT (not in CE's ndis.h)
    pp.fAllocateNetBuffer = TRUE;
    pp.PoolTag = 0x6E6C7742;                // "Bwln"
    pAd->hNblPool = NdisAllocateNetBufferListPool(hMiniport, &pp);
    pAd->pRxFrame = (UCHAR *)LocalAlloc(LMEM_FIXED, BW_FRAME_MAX);
    if (pAd->hNblPool != NULL && pAd->pRxFrame != NULL)
        pAd->pRxMdl = NdisAllocateMdl(hMiniport, pAd->pRxFrame, BW_FRAME_MAX);
    if (pAd->pRxMdl != NULL)
        pAd->pRxNbl = NdisAllocateNetBufferAndNetBufferList(pAd->hNblPool, 0, 0,
                                                            (PMDL)pAd->pRxMdl, 0, 0);
    if (pAd->pRxNbl == NULL)
    {
        BWERR((TEXT("BCMWLAN: cannot allocate the receive NBL (pool %p, buffer %p, MDL %p)\r\n"),
                 pAd->hNblPool, pAd->pRxFrame, pAd->pRxMdl));
        RxResFree(pAd);
        return FALSE;
    }
    return TRUE;
}

static VOID MpHalt(NDIS_HANDLE hContext, NDIS_HALT_ACTION Action)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)hContext;

    EnterCriticalSection(&pAd->csNdis);
    pAd->fMiniportActive = FALSE;
    pAd->fPaused = TRUE;
    pAd->hMiniport = NULL;
    RxResFree(pAd);
    LeaveCriticalSection(&pAd->csNdis);
    BWLOG((TEXT("BCMWLAN: miniport halt (action %u)\r\n"), Action));
}

static NDIS_STATUS MpInitialize(NDIS_HANDLE hMiniport, NDIS_HANDLE hDriverContext,
                                    PNDIS_MINIPORT_INIT_PARAMETERS pParams)
{
    PBW_ADAPTER pAd = s_pAdapter;
    NDIS_STATUS st;

    UNREFERENCED_PARAMETER(hDriverContext);
    UNREFERENCED_PARAMETER(pParams);

    if (pAd == NULL || pAd->fClosing)
    {
        BWERR((TEXT("BCMWLAN: MiniportInitializeEx without an attached adapter\r\n")));
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    SetDefaults();
    st = SetAttributes(pAd, hMiniport);
    if (st != NDIS_STATUS_SUCCESS)
        return st;
    if (!RxResAlloc(pAd, hMiniport))
        return NDIS_STATUS_RESOURCES;

    // A miniport starts paused; NDIS calls MiniportRestart next.
    EnterCriticalSection(&pAd->csNdis);
    pAd->hMiniport = hMiniport;
    pAd->fPaused = TRUE;
    pAd->fMiniportActive = TRUE;
    LeaveCriticalSection(&pAd->csNdis);

    BWLOG((TEXT("BCMWLAN: miniport initialized (Native 802.11 ExtSTA, %u OIDs, MAC %02x:%02x:%02x:%02x:%02x:%02x)\r\n"),
              WN_COUNT(s_aSupportedOids), pAd->abMac[0], pAd->abMac[1], pAd->abMac[2],
              pAd->abMac[3], pAd->abMac[4], pAd->abMac[5]));
    return NDIS_STATUS_SUCCESS;
}

static VOID MpUnload(PDRIVER_OBJECT pDriverObject)
{
    UNREFERENCED_PARAMETER(pDriverObject);
    if (s_hDriver != NULL)
        NdisMDeregisterMiniportDriver(s_hDriver);
    s_hDriver = NULL;
}

//------------------------------------------------------------------------------
// Status indications (connection thread, OID handler)
//------------------------------------------------------------------------------
BOOL BwNdisIndicate(PBW_ADAPTER pAd, LONG lStatus, PVOID pvRequestId,
                      PVOID pvBuf, DWORD cb)
{
    NDIS_STATUS_INDICATION ind;
    BOOL fSent = FALSE;

    EnterCriticalSection(&pAd->csNdis);
    if (pAd->fMiniportActive)
    {
        memset(&ind, 0, sizeof(ind));
        ind.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
        ind.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
        ind.Header.Size = sizeof(NDIS_STATUS_INDICATION);
        ind.SourceHandle = pAd->hMiniport;
        ind.StatusCode = (NDIS_STATUS)lStatus;
        ind.RequestId = pvRequestId;
        ind.StatusBuffer = pvBuf;
        ind.StatusBufferSize = cb;
        NdisMIndicateStatusEx(pAd->hMiniport, &ind);
        fSent = TRUE;
    }
    LeaveCriticalSection(&pAd->csNdis);
    if (!fSent)
        BWERR((TEXT("BCMWLAN: status 0x%08x not indicated (miniport not active)\r\n"), lStatus));
    return fSent;
}

void BwNdisScanDone(PBW_ADAPTER pAd, PVOID pvRequestId, BOOL fOk)
{
    NDIS_STATUS stScan = fOk ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE;

    if (BwNdisIndicate(pAd, NDIS_STATUS_DOT11_SCAN_CONFIRM, pvRequestId, &stScan, sizeof(stScan)))
        BWLOG((TEXT("BCMWLAN: scan confirm 0x%08x\r\n"), stScan));
}

//------------------------------------------------------------------------------
// Receive indication (RX thread)
//------------------------------------------------------------------------------
#define WN_WH_LEN             24      // 3-address 802.11 header

void BwNdisRxFrame(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb)
{
    PNET_BUFFER_LIST pNbl;
    PNET_BUFFER pNb;
    PMDL pMdl;
    DOT11_EXTSTA_RECV_CONTEXT ctx;
    DWORD cbOut = 0, dwNum = 0, cbBody;
    UCHAR *p;
    BOOL fSnap;

    // Our own group frames come back from the access point
    if (cb < 14 || cb - 14 + 8 + WN_WH_LEN > BW_FRAME_MAX || memcmp(pb + 6, pAd->abMac, 6) == 0)
    {
        pAd->dwRxDataDrop++;
        return;
    }
    fSnap = ((pb[12] << 8) | pb[13]) >= 0x0600;

    EnterCriticalSection(&pAd->csNdis);
    if (pAd->fMiniportActive && !pAd->fPaused && pAd->pRxNbl != NULL)
    {
        // Data frame from the access point: to us, from it, original sender
        p = pAd->pRxFrame;
        p[0] = 0x08;
        p[1] = 0x02;
        p[2] = p[3] = 0;
        memcpy(p + 4, pb, 6);
        memcpy(p + 10, pAd->abBssid, 6);
        memcpy(p + 16, pb + 6, 6);
        p[22] = p[23] = 0;
        p += WN_WH_LEN;
        cbBody = cb - 14;
        cbOut = WN_WH_LEN + cbBody;
        if (fSnap)
        {
            p[0] = p[1] = 0xAA;
            p[2] = 0x03;
            p[3] = p[4] = p[5] = 0;
            p[6] = pb[12];
            p[7] = pb[13];
            p += 8;
            cbOut += 8;
        }
        memcpy(p, pb + 14, cbBody);

        pNbl = (PNET_BUFFER_LIST)pAd->pRxNbl;
        pMdl = (PMDL)pAd->pRxMdl;
        pNb = NET_BUFFER_LIST_FIRST_NB(pNbl);
        pMdl->ByteCount = cbOut;
        pMdl->Next = NULL;
        NET_BUFFER_FIRST_MDL(pNb) = pMdl;
        NET_BUFFER_CURRENT_MDL(pNb) = pMdl;
        NET_BUFFER_DATA_OFFSET(pNb) = 0;
        NET_BUFFER_CURRENT_MDL_OFFSET(pNb) = 0;
        NET_BUFFER_DATA_LENGTH(pNb) = cbOut;
        NET_BUFFER_NEXT_NB(pNb) = NULL;

        memset(&ctx, 0, sizeof(ctx));
        ctx.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        ctx.Header.Revision = DOT11_EXTSTA_RECV_CONTEXT_REVISION_1;
        ctx.Header.Size = sizeof(ctx);
        ctx.uPhyId = 0;
        ctx.uChCenterFrequency = ChanToMhz(pAd->bBssChan);
        ctx.usNumberOfMPDUsReceived = 1;
        ctx.lRSSI = pAd->iRssi;
        ctx.ucDataRate = 108;
        NET_BUFFER_LIST_INFO(pNbl, MediaSpecificInformation) = &ctx;
        NET_BUFFER_LIST_STATUS(pNbl) = NDIS_STATUS_SUCCESS;
        NET_BUFFER_LIST_NEXT_NBL(pNbl) = NULL;

        NdisMIndicateReceiveNetBufferLists(pAd->hMiniport, pNbl, 0, 1,
                                           NDIS_RECEIVE_FLAGS_RESOURCES);
        NET_BUFFER_LIST_INFO(pNbl, MediaSpecificInformation) = NULL;
        dwNum = ++pAd->dwRxDataInd;
    }
    else
    {
        pAd->dwRxDataDrop++;
    }
    LeaveCriticalSection(&pAd->csNdis);

    if (dwNum != 0 && dwNum <= WN_DATA_LOG_MAX)
        LogData(TEXT("RX"), dwNum, pAd->pRxFrame, cbOut, WN_WH_LEN,
                    pAd->pRxFrame + 16, pAd->iRssi);
}

//------------------------------------------------------------------------------
// DriverEntry: called by NDIS when it loads the DLL for the BCMWLAN miniport
//------------------------------------------------------------------------------
NTSTATUS DriverEntry(IN PDRIVER_OBJECT DriverObject, IN PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS mc;
    NDIS_STATUS st;

    BWLOG((TEXT("BCMWLAN: DriverEntry (NDIS %u.%u miniport)\r\n"),
              WN_NDIS_MAJOR, WN_NDIS_MINOR));

    memset(&mc, 0, sizeof(mc));
    mc.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    mc.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1;
    mc.Header.Size = sizeof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS);
    mc.MajorNdisVersion = WN_NDIS_MAJOR;
    mc.MinorNdisVersion = WN_NDIS_MINOR;
    mc.MajorDriverVersion = 1;
    mc.MinorDriverVersion = 0;
    mc.InitializeHandlerEx = MpInitialize;
    mc.HaltHandlerEx = MpHalt;
    mc.UnloadHandler = MpUnload;
    mc.PauseHandler = MpPause;
    mc.RestartHandler = MpRestart;
    mc.OidRequestHandler = MpOidRequest;
    mc.SendNetBufferListsHandler = MpSendNbls;
    mc.ReturnNetBufferListsHandler = MpReturnNbls;
    mc.CancelSendHandler = MpCancelSend;
    mc.CheckForHangHandlerEx = NULL;
    mc.ResetHandlerEx = MpReset;
    mc.DevicePnPEventNotifyHandler = MpPnPEvent;
    mc.ShutdownHandlerEx = MpShutdown;
    mc.CancelOidRequestHandler = MpCancelOidRequest;

    st = NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL, &mc, &s_hDriver);
    if (st != NDIS_STATUS_SUCCESS)
    {
        BWERR((TEXT("BCMWLAN: NdisMRegisterMiniportDriver failed 0x%08x\r\n"), st));
        s_hDriver = NULL;
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
// Adapter registration (start and stop of the driver)
//------------------------------------------------------------------------------
static DWORD WINAPI RegisterThread(LPVOID lpv)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)lpv;
    NDIS_STATUS st;
    DWORD i;

    for (i = 0; i < WN_REG_RETRIES && !pAd->fClosing; i++)
    {
        st = NDIS_STATUS_FAILURE;
        NdisRegisterAdapter(&st, s_szMiniport, s_szInstance);
        if (st == NDIS_STATUS_SUCCESS)
        {
            pAd->fNdisRegistered = TRUE;
            BWLOG((TEXT("BCMWLAN: NDIS adapter %s registered\r\n"), s_szInstance));
            return 0;
        }
        if (i == 0 || (i % 5) == 4)
            BWERR((TEXT("BCMWLAN: NdisRegisterAdapter failed 0x%08x (try %u), retrying\r\n"),
                      st, i + 1));
        if (WaitForSingleObject(pAd->hStopEvent, WN_REG_RETRY_MS) == WAIT_OBJECT_0)
            break;
    }
    if (!pAd->fClosing)
        BWERR((TEXT("BCMWLAN: giving up on NdisRegisterAdapter\r\n")));
    return 0;
}

// After the radio and receive path have started: register the NDIS adapter
// (in a thread, because NDIS may not be ready yet and MiniportInitializeEx
// runs inside NdisRegisterAdapter).
BOOL BwNdisAttach(PBW_ADAPTER pAd)
{
    if (s_pAdapter != NULL)
    {
        BWERR((TEXT("BCMWLAN: only one adapter is supported\r\n")));
        return FALSE;
    }
    s_pAdapter = pAd;
    pAd->hRegThread = CreateThread(NULL, 0, RegisterThread, pAd, 0, NULL);
    if (pAd->hRegThread == NULL)
    {
        s_pAdapter = NULL;
        return FALSE;
    }
    return TRUE;
}

// Before the chip is stopped: deregister the adapter and make sure the
// miniport has been halted. pAd->fClosing and hStopEvent are already set.
void BwNdisDetach(PBW_ADAPTER pAd)
{
    NDIS_STATUS st;
    DWORD i;

    if (pAd->hRegThread != NULL)
    {
        WaitForSingleObject(pAd->hRegThread, 10000);
        CloseHandle(pAd->hRegThread);
        pAd->hRegThread = NULL;
    }

    if (pAd->fNdisRegistered)
    {
        st = NDIS_STATUS_FAILURE;
        NdisDeregisterAdapter(&st, s_szInstance);
        BWLOG((TEXT("BCMWLAN: NdisDeregisterAdapter -> 0x%08x\r\n"), st));
        pAd->fNdisRegistered = FALSE;
    }

    for (i = 0; i < 200 && pAd->fMiniportActive; i++)
        Sleep(50);
    if (pAd->fMiniportActive)
        BWERR((TEXT("BCMWLAN: miniport still active after deregister\r\n")));

    if (s_pAdapter == pAd)
        s_pAdapter = NULL;
}
