zephyr_library()
zephyr_library_sources(
  core/mms_ber.c
  core/mms_core.c
  core/mms_model.c
  core/mms_report.c
  core/mms_service.c
)
zephyr_library_sources_ifdef(CONFIG_ZELOS_MMS zephyr/mms.c)
