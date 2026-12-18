$(call add-hdrs,fd_diff_stream.h fd_diff_capture.h fd_diff_shadow.h)
$(call add-objs,fd_diff_stream fd_diff_capture,fd_flamenco)
ifdef FD_HAS_HOSTED
$(call add-objs,fd_diff_shadow fd_diff_txn,fd_flamenco)
$(call make-unit-test,bench_diff_shadow,bench_diff_shadow,fd_flamenco fd_ballet fd_util)
$(call make-unit-test,test_diff_shadow,test_diff_shadow,fd_flamenco_test fd_flamenco fd_tango fd_ballet fd_util fd_disco)
$(call make-unit-test,test_diff_txn,test_diff_txn,fd_flamenco_test fd_flamenco fd_tango fd_ballet fd_util fd_disco)
$(call run-unit-test,test_diff_txn)
$(OBJDIR)/unit-test/test_diff_txn $(OBJDIR)/unit-test/test_diff_shadow: $(call exe-lib-deps,$(VENDOR_LINK_LIBS))
$(call make-unit-test,test_diff_stream,test_diff_stream,fd_flamenco)
$(call run-unit-test,test_diff_stream)
$(call make-unit-test,bench_diff_stream,bench_diff_stream,fd_flamenco)
$(call make-unit-test,test_diff_replay,test_diff_replay,fd_flamenco_test fd_flamenco fd_tango fd_ballet fd_util fd_disco)
$(call make-unit-test,bench_diff_peak,bench_diff_peak,fd_flamenco_test fd_flamenco fd_tango fd_ballet fd_util fd_disco)
$(OBJDIR)/unit-test/test_diff_replay $(OBJDIR)/unit-test/bench_diff_peak: $(call exe-lib-deps,$(VENDOR_LINK_LIBS))
ifdef DIFF_BANK_TEST
$(OBJDIR)/obj/flamenco/diff_stream/test_diff_banks.o: private CFLAGS+=-ffunction-sections -fdata-sections
$(OBJDIR)/unit-test/test_diff_banks: private LDFLAGS+=-Wl,--gc-sections,--wrap=fd_accdb_unwrite_one,--wrap=fd_accdb_release_ab
$(call make-unit-test,test_diff_banks,test_diff_banks,fd_flamenco_test fd_flamenco fd_disco fd_discof fd_choreo fd_tango fd_ballet fd_util_test fd_util)
$(OBJDIR)/unit-test/test_diff_banks: $(call exe-lib-deps,$(VENDOR_LINK_LIBS))
endif
$(OBJDIR)/unit-test/test_diff_stream $(OBJDIR)/unit-test/bench_diff_stream: $(call exe-lib-deps,$(VENDOR_LINK_LIBS))
endif
