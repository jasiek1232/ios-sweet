# Credits

ios-sweet is MIT-licensed (LICENSE). `xnu/patches/` modify Apple's XNU (Apple Public Source License 2.0).

Parts of the miami (Motorola Edge 30 Neo) port come from other projects:

- **ios-flame** (dipa-studio/ios-flame, MIT; the iOS port to the Pixel 4): `/dev/pmem` (patch 0131, from
  ios-flame's 0094) and, on the `wifi` branch, its userland Wi-Fi stack (`wland`), the `netsvc` / `nettest`
  tools and the en0/Apple80211 kernel side for wifid (patch 0134, from ios-flame's 0123/0124, which carry
  ios-topaz's redwood_* files from "darwin-redwood", topaz 0128 and HackiOS's keystore wrap). ios-flame credits ios-topaz and HackiOS for that Wi-Fi work and follows Linux's ath10k, QRTR, GLINK,
  SMP2P and remoteproc drivers and Bjorn Andersson's rmtfs / pd-mapper / tqftpserv.
- **metal2vulkan**, **Mesa/Turnip**, NativeMetal and UniXNU (via ios-flame's Metal work): see the metal workflow.
