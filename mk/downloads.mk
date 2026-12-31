# ---- What is downloaded ------------------------------------------------------
# Not in git, and fetched the first time it is needed; get-deps.sh does all of it at
# once. For another version change its number and its checksum here.

# The Limine boot protocol, downloaded too (get-deps.sh).
kernel/core/limine.h:
	curl -fL --retry 5 -o $@ https://raw.githubusercontent.com/Limine-Bootloader/limine-protocol/trunk/include/limine.h

# The 8x16 font (item 64) is downloaded, not kept in git: made here when
# it is missing, so an older checkout builds without running get-deps.sh.
FONT_URL := https://raw.githubusercontent.com/fcambus/spleen/2.1.0/spleen-8x16.bdf
kernel/drivers/console/font8x16.h:
	@mkdir -p build
	curl -fL -o build/spleen-8x16.bdf $(FONT_URL)
	python3 tools/bdf_to_c.py build/spleen-8x16.bdf $@ font8x16
	rm -f build/spleen-8x16.bdf

# The same font's other characters (é, ─, Ж ...), for programs.
kernel/drivers/console/font8x16_more.h:
	@mkdir -p build
	curl -fL -o build/spleen-more.bdf $(FONT_URL)
	python3 tools/bdf_to_c.py build/spleen-more.bdf $@ font8x16_more more
	rm -f build/spleen-more.bdf

DOWNLOADED_HEADERS := kernel/core/limine.h kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h

# DejaVu Sans, the desktop's smooth font (user/lib/ui/font.c), from its
# authors' release.
DEJAVU_URL := https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-sans-ttf-2.37.zip
DEJAVU_SHA := 5c6e497a2f36552cb5ffb112c413a6af39c0f3c47653662b90b4fa6499822fd7
third_party/dejavu/DejaVuSans.ttf:
	@mkdir -p build third_party/dejavu
	curl -fL -o build/dejavu.zip $(DEJAVU_URL)
	echo "$(DEJAVU_SHA)  build/dejavu.zip" | sha256sum -c -
	python3 -c "import zipfile; z = zipfile.ZipFile('build/dejavu.zip'); [open('third_party/dejavu/' + n.split('/')[-1], 'wb').write(z.read(n)) for n in z.namelist() if n.endswith(('LICENSE', 'DejaVuSans.ttf'))]"
	rm -f build/dejavu.zip

# TLS, for https (docs/tls.md): Mbed TLS 4.1, whose branch gets fixes until March
# 2029, as one archive with user/tls/*.c, which is all that programs see of it.
# Programs that do not use it get nothing of it. For a newer version: change
# the number and the checksum, and add what the linker then misses to the list.
MBEDTLS_VERSION := 4.1.2
MBEDTLS_URL := https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBEDTLS_VERSION)/mbedtls-$(MBEDTLS_VERSION).tar.bz2
MBEDTLS_SHA := 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126
MBEDTLS_FILES := $(addprefix tf-psa-crypto/drivers/builtin/src/,aes aesni bignum bignum_core block_cipher chacha20 \
                chachapoly ecdsa ecp ecp_curves gcm poly1305 psa_crypto_aead psa_crypto_cipher psa_crypto_ecp \
                psa_crypto_hash psa_crypto_mac psa_crypto_rsa psa_util_internal rsa rsa_alt_helpers sha256 sha512) \
                $(addprefix tf-psa-crypto/utilities/,asn1parse asn1write base64 constant_time oid) \
                $(addprefix tf-psa-crypto/extras/,md pk pk_ecc pk_rsa pk_wrap pkparse) \
                $(addprefix tf-psa-crypto/platform/,platform_util threading) \
                $(addprefix tf-psa-crypto/core/,psa_crypto psa_crypto_client psa_crypto_driver_wrappers_no_static \
                psa_crypto_slot_management psa_util) \
                $(addprefix library/,ssl_ciphersuites ssl_client ssl_msg ssl_tls ssl_tls12_client ssl_tls13_client \
                ssl_tls13_generic ssl_tls13_keys x509 x509_crt x509_oid)
MBEDTLS_PARTS := LICENSE include library tf-psa-crypto/include tf-psa-crypto/core tf-psa-crypto/dispatch tf-psa-crypto/extras \
                 tf-psa-crypto/platform tf-psa-crypto/utilities tf-psa-crypto/drivers/builtin
MBEDTLS := third_party/mbedtls-$(MBEDTLS_VERSION)
$(MBEDTLS)/.fetched:
	mkdir -p third_party
	curl -fsSL --retry 5 -o $(MBEDTLS).tar.bz2 $(MBEDTLS_URL)
	echo "$(MBEDTLS_SHA)  $(MBEDTLS).tar.bz2" | sha256sum -c -
	tar -xjf $(MBEDTLS).tar.bz2 -C third_party $(addprefix mbedtls-$(MBEDTLS_VERSION)/,$(MBEDTLS_PARTS))
	touch $@

# The authorities that vouch for web sites: Mozilla's list, as the Python package
# certifi carries it. /etc/certificates/mozilla.pem on the disk.
CERTIFI_VERSION := 2026.11.20
CERTIFI_URL := https://files.pythonhosted.org/packages/6d/39/5eec3296860b94ac20bb8ed807725b88f6adfab3f343df592afd975f5f86/certifi-2026.11.20-py3-none-any.whl
CERTIFI_SHA := 7422df25243767b9877031a2248cb14d09ddac9beee846f4cef3d5c9191d488f
CERTIFICATES := third_party/certificates-$(CERTIFI_VERSION)
$(CERTIFICATES)/mozilla.pem:
	mkdir -p $(CERTIFICATES)
	curl -fsSL --retry 5 -o $(CERTIFICATES)/certifi.zip $(CERTIFI_URL)
	echo "$(CERTIFI_SHA)  $(CERTIFICATES)/certifi.zip" | sha256sum -c -
	python3 -c "import zipfile; z = zipfile.ZipFile('$(CERTIFICATES)/certifi.zip'); [open('$(CERTIFICATES)/' + to, 'wb').write(z.read(n)) for end, to in (('licenses/LICENSE', 'LICENSE'), ('certifi/cacert.pem', 'mozilla.pem')) for n in z.namelist() if n.endswith(end)]"

.PHONY: tls-sources
tls-sources: $(MBEDTLS)/.fetched $(CERTIFICATES)/mozilla.pem

# Lua 5.4 (item 70): a real program on this C library, as /bin/lua. Its
# source comes from Lua's GitHub mirror, as one archive, the first time (get-deps.sh does
# it too) into third_party/lua, and builds as one file, onelua.c.
LUA_VERSION := v5.4.7
LUA_URL := https://github.com/lua/lua/archive/refs/tags/$(LUA_VERSION).tar.gz
LUA_FILES := onelua.c lua.c lprefix.h lua.h luaconf.h lualib.h lauxlib.h \
             lapi.c lcode.c lctype.c ldebug.c ldo.c ldump.c lfunc.c lgc.c llex.c lmem.c \
             lobject.c lopcodes.c lparser.c lstate.c lstring.c ltable.c ltm.c lundump.c \
             lvm.c lzio.c lauxlib.c lbaselib.c lcorolib.c ldblib.c liolib.c lmathlib.c \
             loadlib.c loslib.c lstrlib.c ltablib.c lutf8lib.c linit.c \
             lapi.h lcode.h lctype.h ldebug.h ldo.h lfunc.h lgc.h ljumptab.h llex.h \
             llimits.h lmem.h lobject.h lopcodes.h lopnames.h lparser.h lstate.h \
             lstring.h ltable.h ltm.h lundump.h lvm.h lzio.h
third_party/lua/.fetched:
	rm -rf third_party/lua.part
	mkdir -p third_party/lua.part
	curl -fsSL --retry 5 -o third_party/lua.part/lua.tar.gz $(LUA_URL)
	tar -xzf third_party/lua.part/lua.tar.gz -C third_party/lua.part --strip-components=1 \
	    $(addprefix lua-$(LUA_VERSION:v%=%)/,$(LUA_FILES))
	rm third_party/lua.part/lua.tar.gz
	rm -rf third_party/lua
	mv third_party/lua.part third_party/lua
	touch $@
