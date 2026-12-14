# Reference server: one source built once per readiness mechanism, so that
# variants differ only in the kernel interface. It is the control target used
# to confirm that the load generator is not the bottleneck.
c-ref_PLATFORMS := linux darwin
ifeq ($(NB_PLATFORM),linux)
c-ref_VARIANTS := epoll poll
else
c-ref_VARIANTS := kqueue poll
endif
c-ref_ROLE := control
c-ref_NOTES :=
c-ref_BUILD := $(foreach v,$(c-ref_VARIANTS),$(BUILD_DIR)/targets/c-ref/server-$(v))

$(BUILD_DIR)/targets/c-ref/server-%: targets/c-ref/server.c $(BUILD_DIR)/lib/nbp.o $(BUILD_DIR)/lib/ev_%.o
	@mkdir -p $(@D)
	$(NB_COMPILE) -pthread $(LDFLAGS) $^ $(LDLIBS) -o $@
