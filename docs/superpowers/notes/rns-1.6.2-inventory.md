# RNS 1.6.1 to 1.6.2: inventory and measurements

The oracle moved from `f55c0c6ea618ebae33e7d3ab2e37b200ce0b0d81` (1.6.1 with the rngit media fix) to
`88bbf939a8e2a3b61f2504d011cfd685c9de290c` (tag `1.6.2`, 2026-12-02). Nine library files changed.

## Changes

| Upstream change | Here |
| --- | --- |
| Interface discovery stamps are searched over the 32 byte hash itself, no longer over an expanded workblock. The old form is still read, until 1.6.3 | Wire format: followed. Both forms are read, the new one is sent |
| `AUTOCONNECT_MIN_V` 1.5.7 to 1.6.1 | Followed |
| Stamps on announces, path requests and link requests enforced by default. `enforce_stamps = No` has no effect: the reference acts on Yes only | The oracle is told not to enforce in tests that are not about it (`tests/oracle_env`) |
| Link requests stamped at the default cost when the destination announced none | Default of the daemon |
| A second announce of a destination within one second waits 2.5 s, a third is dropped | Local behavior, visible to receivers |
| `static_transport_identity` required for discoverable interfaces without transport | Not needed: our transport identity is always the stored one |
| `Link` packet callback batching, `Resource` registration order, Android `KISSInterface` | Irrelevant: threading and platform matters of the Python code |

## Measurements (2026-12-23, before any change here, `main` at `60c6697`)

- 76 interop tests against unmodified 1.6.2: 41 passed, 35 failed. With enforcement switched off in the reference
  one failed, `reticulum_node_process_disc_listen_ref`: the discovery stamp format.
- 374 own tests with the daemon enforcing by default: 27 failed, those that simulate unstamped peers.
