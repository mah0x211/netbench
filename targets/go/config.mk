# Go standard library server: one goroutine per connection on the runtime's
# network poller. The toolchain is fetched at a pinned version.
# The toolchain is fetched for amd64 and arm64 only.
ifneq ($(filter x86_64 amd64 aarch64 arm64,$(shell uname -m)),)
go_PLATFORMS := linux darwin
else
go_PLATFORMS :=
endif
go_VARIANTS := std
go_ROLE := subject
go_NOTES := GOMAXPROCS is set to the worker count: that many scheduler slots run the goroutines that serve connections, which may move between OS threads. The runtime also runs its own threads (sysmon, garbage collection), whose CPU time is counted.
go_DEPS := targets/go/deps/.revision
go_BUILD := $(BUILD_DIR)/targets/go/server

GO_TOOL := $(abspath targets/go/deps/go/bin/go)
GO_ENV := GOROOT=$(abspath targets/go/deps/go) \
	GOTOOLCHAIN=local GOENV=off GOTELEMETRY=off CGO_ENABLED=0 \
	GOPATH=$(abspath $(BUILD_DIR))/targets/go/gopath \
	GOCACHE=$(abspath $(BUILD_DIR))/targets/go/cache

targets/go/deps/.revision: targets/go/fetch.sh
	sh targets/go/fetch.sh

$(BUILD_DIR)/targets/go/server: targets/go/server.go targets/go/go.mod targets/go/deps/.revision
	@mkdir -p $(@D)
	cd targets/go && $(GO_ENV) $(GO_TOOL) build -trimpath -o $(abspath $@) .
