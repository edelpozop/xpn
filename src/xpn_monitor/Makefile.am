
#
# xpn_monitor: per-node resource monitor (only depends on libc)
#

bin_PROGRAMS          = xpn_monitor
xpn_monitor_SOURCES   = xpn_monitor.c
xpn_monitor_LDADD     = -lm

dist_bin_SCRIPTS      = xpn_monitor_viewer.py xpn_stats_report.py
dist_pkgdata_DATA     = xpn_monitor_dashboard.html
EXTRA_DIST            = README.md
