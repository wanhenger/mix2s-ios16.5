/* Shared kernel / ath10k boundary. The station thread owns every driver call. */
#ifndef POLARIS_HOTSPOT_AP_H
#define POLARIS_HOTSPOT_AP_H
struct polaris_ap_request {
    unsigned char ssid[32], password[63];
    unsigned char ssid_length, password_length;
};
enum polaris_ap_event { AP_POLL, AP_MGMT, AP_EAPOL, AP_DATA, AP_TX };
struct polaris_ap_ops {
    int (*start)(const struct polaris_ap_request *request, int restore);
    int (*stop)(int restore);
    int (*step)(unsigned event, const unsigned char *frame, unsigned length);
};
void lx_os_ap_register(const struct polaris_ap_ops *ops);
void lx_os_ap_enqueue(unsigned event, const unsigned char *frame, unsigned length);
void lx_os_ap_link(const unsigned char *ap, const unsigned char *peer);
void lx_os_ap_deliver(const unsigned char *frame, unsigned long length);
int polaris_hotspot_ap_start(const unsigned char *ssid, unsigned int ssid_length,
                            const unsigned char *password, unsigned int password_length);
int polaris_hotspot_ap_stop(void);
int polaris_hotspot_ap_status(void);
int polaris_hotspot_ap_error(void);
int polaris_hotspot_tx(const unsigned char *frame, unsigned long length);
#endif

