# What sdk/component.mk has to know about slopinit.

# The version of the next release, only here: slopinit does not print one. 0.1.0 is the package that
# Slopinux/slopinux makes.
RELEASE_VERSION  := 0.1.1
RELEASE_PROGRAMS := slopinit
RELEASE_SOURCES  := LICENSE $(wildcard slopinit/*.[ch]) slopinit/include/slopinit.h \
                    sloplogd/include/sloplogd.h
UBSAN_PROGRAMS   := slopinit-ubsan
# The tests include headers of slopinit/, which the SDK's static analysis does not know.
analyze: CFLAGS += -Islopinit

$(eval $(call BOOT_TEST,slopinit,tests/slopinit/boot.sl,slopinit slopinit-control-test))

# BOOT_TEST boots the ordinary build, and ends with a poweroff. These have another program as PID 1, or
# another end. $(1): the suite, $(2): the script, $(3): the program, $(4): the line that must be on the
# console, $(5): how the machine must end.
define PID1_TEST
QEMU_SUITES += $(1)
.PHONY: $(1)
$(1): $(2) $(BUILD)/.audit-$(3) $(SLOPINIT_CONTROL_TEST_AUDIT)
	@rm -rf $(BUILD)/boot/$(1)
	@mkdir -p $(BUILD)/boot/$(1)/bin
	@cp $(2) $(BUILD)/boot/$(1)/test
	@cp $(BIN)/$(3) $(BUILD)/boot/$(1)/init
	@cp $(SLOPINIT_CONTROL_TEST) $(BUILD)/boot/$(1)/bin
	@chmod -R 755 $(BUILD)/boot/$(1)
	@$(PYTHON) $(SDK)/mkcpio.py $(BUILD)/boot/$(1) $(BUILD)/boot/$(1).cpio
	@cat $(SDK)/image/base.cpio $(BUILD)/boot/$(1).cpio >$(BUILD)/boot/$(1).initramfs
	@BUILD="$(BUILD)" KERNEL="$$(KERNEL)" PYTHON="$(PYTHON)" TIMEOUT="$$(TIMEOUT)" \
	    INITRAMFS="$(BUILD)/boot/$(1).initramfs" LABEL="$(1)" \
	    BANNER_PREFIX= BANNER="$(4)" BANNER_WHOLE=1 EXPECT=$(5) $(SDK)/run-qemu.sh test
endef

$(eval $(call PID1_TEST,run-test-reboot,tests/slopinit/reboot.sl,slopinit,[test] reboot.sl: the kept REBOOT,reboot))
$(eval $(call PID1_TEST,run-test-cad,tests/slopinit/cad.sl,slopinit,slopinit: rebooting,reboot))
run-test-cad: export UNEXPECTED_PATTERN := slopinit: started stall
$(eval $(call PID1_TEST,run-test-queued-reboot,tests/slopinit/queued-reboot.sl,slopinit,[queue-reboot] queued REBOOT and START,reboot))
run-test-queued-reboot: export UNEXPECTED_PATTERN := slopinit: started stall
CAD_TESTS := $(addprefix run-test-cad-,second unsaved held slow reboot poweroff sync quiet rescue boot pair deps)
QEMU_SUITES += run-test-cad-frozen $(CAD_TESTS)
.PHONY: run-test-cad-frozen $(CAD_TESTS)
run-test-cad-frozen: $(BUILD)/.audit-slopinit $(SLOPINIT_CONTROL_TEST_AUDIT)
	@$(PYTHON) scripts/tests/cad-disk.py "$(BUILD)" "$(KERNEL)" frozen
$(CAD_TESTS): run-test-cad-%: $(BUILD)/.audit-slopinit $(SLOPINIT_CONTROL_TEST_AUDIT)
	@$(PYTHON) scripts/tests/cad-disk.py "$(BUILD)" "$(KERNEL)" $*
QEMU_SUITES += run-test-cad-disk
.PHONY: run-test-cad-disk
run-test-cad-disk: $(BUILD)/.audit-slopinit
	@$(PYTHON) scripts/tests/cad-disk.py "$(BUILD)" "$(KERNEL)"
# The cases that need the keys, the power button or the serial line of the machine.
QEMU_SUITES += run-test-machine
.PHONY: run-test-machine
run-test-machine: $(BUILD)/.audit-slopinit
	@BUILD="$(BUILD)" KERNEL="$(KERNEL)" TIMEOUT="$(TIMEOUT)" \
	    $(PYTHON) scripts/tests/machine-test.py $(SLOPINIT)
# A trap of the UBSan build ends PID 1, and the kernel panics.
$(eval $(call PID1_TEST,run-test-ubsan,tests/slopinit/boot.sl,slopinit-ubsan,[result] boot-test: PASS,poweroff))
