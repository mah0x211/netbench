# Node net server: a cluster primary and NETBENCH_WORKERS worker processes,
# run by the official binary distribution fetched at a pinned version.
# The distribution is fetched for x64 and arm64 only.
ifneq ($(filter x86_64 amd64 aarch64 arm64,$(shell uname -m)),)
node_PLATFORMS := linux darwin
else
node_PLATFORMS :=
endif
node_VARIANTS := rr shared
node_ROLE := subject
node_NOTES := The cluster primary forks NETBENCH_WORKERS worker processes and serves no connection. With rr it accepts connections and hands them to the workers in turn; with shared (SCHED_NONE) each worker accepts from the shared listening socket. The ordinary net API reads accepted sockets into 64 KiB buffers, so to request at most NETBENCH_RECV_SIZE bytes per read the server rewraps each accepted socket handle in a net.Socket whose onread buffer is the space after the bytes not yet handled: an undocumented use of the handle option, which Node itself uses for accepted sockets. When reading resumes after a queued response, the server points the next read after those bytes with the handle's undocumented useUserBuffer method.
node_DEPS := targets/node/deps/.revision
node_BUILD := $(BUILD_DIR)/targets/node/.built

targets/node/deps/.revision: targets/node/fetch.sh
	sh targets/node/fetch.sh

# Nothing is compiled: the stamp records that Node is fetched for server.js.
$(BUILD_DIR)/targets/node/.built: targets/node/server.js targets/node/deps/.revision
	@test -x targets/node/deps/node/bin/node || \
		{ echo "Node is not fetched: run make setup" >&2; exit 1; }
	@mkdir -p $(@D)
	@touch $@
