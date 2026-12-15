# OpenResty: nginx's stream module with stream-lua on LuaJIT, built from a
# pinned source with PCRE2 compiled in and without HTTP or SSL.
openresty_PLATFORMS := linux darwin
openresty_VARIANTS := shared reuseport
openresty_ROLE := subject
openresty_NOTES := The nginx master only manages the NETBENCH_WORKERS worker processes. The shared variant uses the default shared listening socket. The reuseport variant gives each worker its own socket with SO_REUSEPORT (Linux spreads connections by hash, and macOS does not spread them).
openresty_DEPS := targets/openresty/deps/.revision
openresty_BUILD := $(BUILD_DIR)/targets/openresty/nginx/sbin/nginx

OPENRESTY_SOURCE := targets/openresty/deps/openresty-1.31.9.1
OPENRESTY_PCRE2 := $(abspath targets/openresty/deps/pcre2-10.49)
OPENRESTY_PREFIX := $(abspath $(BUILD_DIR))/targets/openresty
OPENRESTY_JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)

# resty.core, which stream-lua loads at startup, needs PCRE even without
# regular expressions in use. --with-pcre enables it, as the http rewrite
# module would; --with-pcre=DIR compiles the fetched PCRE2 in. OpenResty adds
# its third-party HTTP modules unless each is disabled.
OPENRESTY_CONFIGURE := --with-pcre --with-pcre=$(OPENRESTY_PCRE2) \
	--without-http --without-http_ssl_module --without-stream_ssl_module \
	--without-lua_resty_openssl --without-lua_resty_rsa \
	--without-ngx_devel_kit_module --without-http_echo_module \
	--without-http_xss_module --without-http_coolkit_module \
	--without-http_srcache_module --without-http_lua_module \
	--without-http_lua_upstream_module --without-http_headers_more_module \
	--without-http_memc_module --without-http_redis2_module \
	--without-http_redis_module --without-http_rds_json_module \
	--without-http_rds_csv_module

$(openresty_DEPS): targets/openresty/fetch.sh
	sh targets/openresty/fetch.sh

$(openresty_BUILD): $(openresty_DEPS) targets/openresty/config.mk
	cd $(OPENRESTY_SOURCE) && ./configure -j$(OPENRESTY_JOBS) \
		--prefix="$(OPENRESTY_PREFIX)" --with-cc="$(CC)" $(OPENRESTY_CONFIGURE)
	$(MAKE) -C $(OPENRESTY_SOURCE) $(if $(filter -j%,$(MAKEFLAGS)),,-j$(OPENRESTY_JOBS))
	$(MAKE) -C $(OPENRESTY_SOURCE) install
