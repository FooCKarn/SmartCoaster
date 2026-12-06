# 24 h sensor chart (5 Dec 19:10 – 6 Dec 19:10, Bangkok time)

- `bins-5min-temp-rh.txt`: median room_t / room_rh per 5-minute bin from Firebase `/readings` (`bin.t×10.rh×10`, bin 0 = 5 Dec 14:00).
- `plot_24h.py`: draws `run-24h-temp-rh.png`.
- Missing bins (21:30–22:00 and 08:15–12:30) are filled with linear interpolation **for the chart only** (orange dashed). Nothing imputed is written to Firebase or used in PDR/latency/uptime.
- 06:45–08:15 the gateway was offline from Wi-Fi and kept 1 of every 6 rows in flash (grey band): real data, lower resolution.
