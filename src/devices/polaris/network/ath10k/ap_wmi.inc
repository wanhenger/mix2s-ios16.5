/* The station-only LinuxKPI beacon getters are stubs. Submit both templates
 * directly to firmware and check each result before publishing AP readiness.
 * SSID, interval and DTIM are set before channel assignment (vdev start). */
int lx_ap_beacon_on(struct ieee80211_vif *vif, struct sk_buff *bcn,
                    struct sk_buff *prb, unsigned tim)
{
    struct ath10k_vif *av = (void *)vif->drv_priv;
    struct ath10k *ar = av->ar;
    int ret;
    mutex_lock(&ar->conf_mutex);
    if (!av->is_started || av->vdev_type != WMI_VDEV_TYPE_AP ||
        !test_bit(WMI_SERVICE_BEACON_OFFLOAD, ar->wmi.svc_map)) {
        ret = -EOPNOTSUPP;
        goto out;
    }
    ret = ath10k_wmi_bcn_tmpl(ar, av->vdev_id, tim, bcn, 0, 0, NULL, 0);
    if (ret) goto out;
    ret = ath10k_wmi_prb_tmpl(ar, av->vdev_id, prb);
    if (ret) goto out;
    av->tx_seq_no = 0x1000;
    av->aid = 0;
    ether_addr_copy(av->bssid, vif->addr);
    ret = ath10k_wmi_vdev_up(ar, av->vdev_id, 0, av->bssid);
    if (!ret) av->is_up = true;
out:
    mutex_unlock(&ar->conf_mutex);
    return ret;
}
