all := libaxil axil test test-auth test-routes test-defer
INSTALL_BIN := axil
SERVICE_NAME := axil

LDLIBS-libaxil-Linux := -lrt -lc
LDLIBS-libaxil-OpenBSD := -liconv
LDLIBS-libaxil := -lcorm -lstele -lcrypto -lssl -lxylem
LDFLAGS-libaxil-Darwin := -undefined dynamic_lookup
LDLIBS-libaxil-Windows := -lws2_32 -liconv
LDLIBS-axil := -laxil -lxylem -lstele
LDLIBS-test := -laxil
LDLIBS-test-auth := -laxil -lstele -lxylem
LDLIBS-test-routes := -laxil -lcrypto
# The only OpenSSL use in test-routes is the WebSocket upstream child, which is
# #ifndef _WIN32, and mingw has no -lcrypto.
LDLIBS-test-routes-Windows :=
LDLIBS-test-defer := -laxil

CFLAGS := -g
CFLAGS-Windows := -masm=intel

libaxil-obj-y-Unix := src/axil-posix.o
libaxil-obj-y-Windows := src/axil-win.o
libaxil-obj-y := src/axil-status.o src/axil-encode.o src/axil-tls.o src/axil-query.o src/axil-http.o

-include ttypt/include.mk

test: all
	sh ./test.sh
