TC25_HICHANNEL_VERSION = 824b817f889c2cbff1d48fcdb18ab494a68f69d1
TC25_HICHANNEL_GIT_SITE = https://github.com/LuckfoxTECH/luckfox-pico.git
TC25_HICHANNEL_SITE = file://$(TC25_HICHANNEL_DL_DIR)
TC25_HICHANNEL_LICENSE = GPL (module declaration)

# Fetch just the driver from the SDK. Buildroot checks the normalized archive
# and keeps it in its regular download cache for offline builds.
define TC25_HICHANNEL_FETCH_SOURCE
	sh $(TC25_HICHANNEL_PKGDIR)/fetch-source.sh \
		"$(TC25_HICHANNEL_DL_DIR)/$(TC25_HICHANNEL_SOURCE)" \
		"$(TC25_HICHANNEL_GIT_SITE)" "$(TC25_HICHANNEL_VERSION)"
endef
TC25_HICHANNEL_PRE_DOWNLOAD_HOOKS += TC25_HICHANNEL_FETCH_SOURCE

$(eval $(kernel-module))
$(eval $(generic-package))
