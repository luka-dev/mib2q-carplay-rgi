# Convenience entrypoint for mhi2-carplay builds, packaging, and host tests.
# All real logic lives in scripts/; targets below are thin, predictable wrappers.

.PHONY: help build pack hook java renderers wireless test test-fast test-release test-checks test-amp test-wireless test-installer

help:
	@echo "mhi2-carplay build & test targets:"
	@echo "  make build          Full rebuild + flat M.I.B. release ZIPs (install/uninstall/logging)"
	@echo "  make pack           Re-verify & repack release ZIPs without recompiling (--no-build)"
	@echo "  make hook           Build unified QNX hook + APAC library (build/wireless/)"
	@echo "  make java           Build Java HMI patches (carplay_hook.jar + carplay_hook_cn.jar)"
	@echo "  make renderers      Build QNX cluster renderers (maneuver_render + altscreen_render)"
	@echo "  make wireless       Build full QNX wireless stack + unified hook"
	@echo "  make test           Run the entire host test suite (scripts/test_all.sh)"
	@echo "  make test-fast      Run all host tests skipping long libFuzzer runs (--fast)"
	@echo "  make test-release   Full pre-release gate (test_all + ASan/UBSan + optional QEMU ui-e2e)"
	@echo "  make test-checks    Run fast doc/protocol/settings checks only"
	@echo "  make test-amp       Run amplifier SHARC/control contract tests only"
	@echo "  make test-wireless  Run wireless daemon/graft/hook/SI host tests only"
	@echo "  make test-installer Run installer & flat-ZIP E2E tests only"

build:
	./scripts/prepare_install.sh

pack:
	./scripts/prepare_install.sh --no-build

hook:
	./scripts/build_hook.sh

java:
	./scripts/build_java.sh

renderers:
	./scripts/build_renderers.sh

wireless:
	./scripts/build_wireless.sh

test:
	./scripts/test_all.sh

test-fast:
	./scripts/test_all.sh --fast

test-release:
	./scripts/test_release.sh $(if $(INSTALLER),--installer "$(INSTALLER)",)

test-checks:
	./scripts/test_all.sh checks

test-amp:
	./scripts/test_all.sh amp

test-wireless:
	./scripts/test_all.sh wireless

test-installer:
	./scripts/test_all.sh installer
