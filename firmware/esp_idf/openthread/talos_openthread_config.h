// OpenThread settings ESP-IDF's Kconfig does not offer (ADR 0021). Compiled
// into OpenThread through CONFIG_OPENTHREAD_HEADER_CUSTOM, with top priority.
#pragma once

// A node that lost its parent waits longer before each attempt to reattach, up
// to this. The default is 20 minutes: after the hub's Pi (the only router) had
// been down, an alert could wait that long. PROVISIONAL: what this costs the
// batteries during a long outage is measured on the bench.
#define OPENTHREAD_CONFIG_MLE_ATTACH_BACKOFF_MAXIMUM_INTERVAL 60000
// Spreads out nodes that all lost the same router (default 2 s).
#define OPENTHREAD_CONFIG_MLE_ATTACH_BACKOFF_JITTER_INTERVAL 5000
