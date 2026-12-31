if HAS_VULKAN_HEADERS

SUBDIRS = platforms

lib_LTLIBRARIES = \
	libvulkan_hybris_icd.la

libvulkan_hybris_icd_la_SOURCES = \
	vulkan_icd.c \
	ws.c

libvulkan_hybris_icd_la_CFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/common $(ANDROID_HEADERS_CFLAGS) -DPKGLIBDIR="\"$(pkglibdir)/\""
if WANT_TRACE
libvulkan_hybris_icd_la_CFLAGS += -DDEBUG
endif
if WANT_DEBUG
libvulkan_hybris_icd_la_CFLAGS += -ggdb -O0
endif

libvulkan_hybris_icd_la_CXXFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/common $(ANDROID_HEADERS_CFLAGS) -DPKGLIBDIR="\"$(pkglibdir)/\""
if WANT_TRACE
libvulkan_hybris_icd_la_CXXFLAGS += -DDEBUG
endif
if WANT_DEBUG
libvulkan_hybris_icd_la_CXXFLAGS += -ggdb -O0
endif
libvulkan_hybris_icd_la_LDFLAGS = \
	-avoid-version -module -shared -export-dynamic \
	-ldl -lpthread \
	$(top_builddir)/common/libhybris-common.la \
	$(top_builddir)/hardware/libhardware.la

icddir = $(datadir)/vulkan/icd.d
icd_DATA = hybris_icd.json

hybris_icd.json: hybris_icd.json.in Makefile
	sed -e 's|@libdir[@]|$(libdir)|g' $< > $@

CLEANFILES = hybris_icd.json
EXTRA_DIST = hybris_icd.json.in gen_icd_dispatch.py vulkan_icd_generated.h

endif
