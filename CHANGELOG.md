## [1.9.3](https://github.com/chizy7/PinnacleMM/compare/v1.9.2...v1.9.3) (2026-12-28)


### Bug Fixes

* **analytics:** stop the endless recursion in the impact prediction ([#142](https://github.com/chizy7/PinnacleMM/issues/142)) ([dc9b58a](https://github.com/chizy7/PinnacleMM/commit/dc9b58a824eacdd2907d1f8fe339f19598e7525a))
* handle zero depth in both order book implementations ([#139](https://github.com/chizy7/PinnacleMM/issues/139)) ([a429ae4](https://github.com/chizy7/PinnacleMM/commit/a429ae4286e81499100ce8afae8ddd0ef2a7c2b4))
* **strategy:** forget canceled orders in the basic market maker ([#141](https://github.com/chizy7/PinnacleMM/issues/141)) ([95304c4](https://github.com/chizy7/PinnacleMM/commit/95304c4324890bae07684e3c1b1291f313402ac8))
* **strategy:** stop the self-deadlocks in the rl adapter and the ml market maker ([#143](https://github.com/chizy7/PinnacleMM/issues/143)) ([35aa1b6](https://github.com/chizy7/PinnacleMM/commit/35aa1b663f0af57ae344698c6f231c0e1d95a1ad))
* tolerate rounding when an order is filled ([#145](https://github.com/chizy7/PinnacleMM/issues/145)) ([0e9cc0a](https://github.com/chizy7/PinnacleMM/commit/0e9cc0acd0aeed086654d041e49eb543b9ac22bd)), closes [#96](https://github.com/chizy7/PinnacleMM/issues/96)

## [1.9.2](https://github.com/chizy7/PinnacleMM/compare/v1.9.1...v1.9.2) (2026-12-21)


### Bug Fixes

* **build:** stop tuning the Docker image to the build machine's CPU ([#138](https://github.com/chizy7/PinnacleMM/issues/138)) ([b1e91ec](https://github.com/chizy7/PinnacleMM/commit/b1e91ec58b8a2460315b1f41147345fe688c7b30))
* **security:** harden TLS, credential storage, dashboard access and automation ([#137](https://github.com/chizy7/PinnacleMM/issues/137)) ([5d71d0c](https://github.com/chizy7/PinnacleMM/commit/5d71d0caaf83efc31e96d09bb6a1621aaa007a2c)), closes [#76](https://github.com/chizy7/PinnacleMM/issues/76) [#127](https://github.com/chizy7/PinnacleMM/issues/127) [#76](https://github.com/chizy7/PinnacleMM/issues/76) [#127](https://github.com/chizy7/PinnacleMM/issues/127)

## [1.9.1](https://github.com/chizy7/PinnacleMM/compare/v1.9.0...v1.9.1) (2026-10-23)


### Bug Fixes

* **core:** reject fills on terminal order states ([#85](https://github.com/chizy7/PinnacleMM/issues/85)) ([79b91e7](https://github.com/chizy7/PinnacleMM/commit/79b91e75df34d3565591f4b2cd95f838659a4848))

# [1.9.0](https://github.com/chizy7/PinnacleMM/compare/v1.8.1...v1.9.0) (2026-10-23)


### Bug Fixes

* parse REST API query strings ([#72](https://github.com/chizy7/PinnacleMM/issues/72)) ([beb62a4](https://github.com/chizy7/PinnacleMM/commit/beb62a40fbf461fcef69e89c89304e0d2be432dd))


### Features

* apply REST performance time range filters ([#83](https://github.com/chizy7/PinnacleMM/issues/83)) ([58a9bb6](https://github.com/chizy7/PinnacleMM/commit/58a9bb6d204e5092542517596a52fb369fb9c667))

## [1.8.1](https://github.com/chizy7/PinnacleMM/compare/v1.8.0...v1.8.1) (2026-07-21)


### Bug Fixes

* **build:** pin fmt/spdlog and remove unused websocketpp dependency ([#69](https://github.com/chizy7/PinnacleMM/issues/69)) ([a63e131](https://github.com/chizy7/PinnacleMM/commit/a63e131c2e25284f2e4690a9f727a21685bfa617))

# [1.8.0](https://github.com/chizy7/PinnacleMM/compare/v1.7.1...v1.8.0) (2026-04-19)


### Features

* **backtest:** implement tick-by-tick fill loop with JSONL output ([#62](https://github.com/chizy7/PinnacleMM/issues/62)) ([9fb74d6](https://github.com/chizy7/PinnacleMM/commit/9fb74d65d2451ec799aebb3ee82718692a6d9351))

## [1.7.1](https://github.com/chizy7/PinnacleMM/compare/v1.7.0...v1.7.1) (2026-04-19)


### Bug Fixes

* **backtest:** deadlock in printDataStatistics ([#61](https://github.com/chizy7/PinnacleMM/issues/61)) ([211d02b](https://github.com/chizy7/PinnacleMM/commit/211d02b64457d8f165685ce9262b29532e1248f6))

# [1.7.0](https://github.com/chizy7/PinnacleMM/compare/v1.6.0...v1.7.0) (2026-03-03)


### Features

* add multi-instrument support, cross-exchange arbitrage, and performance optimizations ([#56](https://github.com/chizy7/PinnacleMM/issues/56)) ([008a244](https://github.com/chizy7/PinnacleMM/commit/008a24464b8367d61dfde676bcc058180e8bc7ce))

# [1.6.0](https://github.com/chizy7/PinnacleMM/compare/v1.5.0...v1.6.0) (2026-02-20)


### Features

* wire BacktestEngine to --mode backtest CLI ([#54](https://github.com/chizy7/PinnacleMM/issues/54)) ([bc4caa0](https://github.com/chizy7/PinnacleMM/commit/bc4caa04e8ae0954ae71f81fc967307b169913b6))

# [1.5.0](https://github.com/chizy7/PinnacleMM/compare/v1.4.0...v1.5.0) (2026-02-20)


### Features

* implement risk management and (wip: production readiness)  ([#53](https://github.com/chizy7/PinnacleMM/issues/53)) ([5019642](https://github.com/chizy7/PinnacleMM/commit/5019642c5a581737f58fcba0d90d7db772cb880b))

# [1.4.0](https://github.com/chizy7/PinnacleMM/compare/v1.3.1...v1.4.0) (2025-10-13)


### Features

* **security:** implement certificate pinning and reorganize project scripts ([#40](https://github.com/chizy7/PinnacleMM/issues/40)) ([f8aad7d](https://github.com/chizy7/PinnacleMM/commit/f8aad7dc09eb85169d52d22575884a356421e0e4))

## [1.3.1](https://github.com/chizy7/PinnacleMM/compare/v1.3.0...v1.3.1) (2025-10-13)


### Bug Fixes

* **ci:** handle concurrent performance baseline updates ([be671d3](https://github.com/chizy7/PinnacleMM/commit/be671d351a48f3eca6a639b79ee27f59739d2c78))
* correct GH_TOKEN environment variable in dependabot workflow ([65a6b5f](https://github.com/chizy7/PinnacleMM/commit/65a6b5f3556c1d493fcb2f21732bda86ca8a71b3))

# [1.3.0](https://github.com/chizy7/PinnacleMM/compare/v1.2.0...v1.3.0) (2025-10-13)


### Features

* implement persistence recovery and maintenance in PersistenceManager ([224d3fb](https://github.com/chizy7/PinnacleMM/commit/224d3fb34737db725dd2799c8bf93bc13a1af7b5))

# [1.2.0](https://github.com/chizy7/PinnacleMM/compare/v1.1.0...v1.2.0) (2025-10-12)


### Features

* implement JSON serialization for StrategyConfig ([9d5509a](https://github.com/chizy7/PinnacleMM/commit/9d5509a6155304aa1c1601eddff74593d886e467))

# [1.1.0](https://github.com/chizy7/PinnacleMM/compare/v1.0.2...v1.1.0) (2025-10-08)


### Features

* add ML enhancements, real-time visualization, and advanced testing ([d613915](https://github.com/chizy7/PinnacleMM/commit/d6139154ddae5e30b22eac63e856ec81bcc39054))

## [1.0.2](https://github.com/chizy7/PinnacleMM/compare/v1.0.1...v1.0.2) (2025-09-18)


### Bug Fixes

* resolve critical memory leak in LockFreeOrderBook and re-enable disabled tests ([6dc3e6d](https://github.com/chizy7/PinnacleMM/commit/6dc3e6de76f23405e40f5dfee73a56441d9a476c))

## [1.0.1](https://github.com/chizy7/PinnacleMM/compare/v1.0.0...v1.0.1) (2025-09-16)


### Bug Fixes

* add git pull --rebase before push in performance baseline job ([f31a152](https://github.com/chizy7/PinnacleMM/commit/f31a1525fc223fb5e7e2b85975457eb1f8f3d494))

# 1.0.0 (2025-09-16)


### Bug Fixes

* add GitHub Actions permissions for semantic-release ([bc7c091](https://github.com/chizy7/PinnacleMM/commit/bc7c09176e2ea3b4974403f78c214a73e7c3859d))
* Add spdlog/fmt dependencies and update documentation ([06e7dbb](https://github.com/chizy7/PinnacleMM/commit/06e7dbbc91bf8367ac7e2fca05a969ad81e3bdd9))


### Features

* CI/CD pipeline, security enhancements and semantic versioning ([4c8e3d1](https://github.com/chizy7/PinnacleMM/commit/4c8e3d18c85d8a141417893ef5c25c9e3ccade4f))
