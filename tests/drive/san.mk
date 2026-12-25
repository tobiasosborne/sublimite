# The shipped program built with ASan and UBSan, for tests/drive/attack.py --sanitized:
#   make -f tests/drive/san.mk build/san/sublimite-v2
include Makefile

$(B)/san/$(APP_ID): $(B)/san/src/main.o $(call libs_desc,san)
	$(CC_san) $(SAN_F) -pthread $< $(call libs_desc,san) $(LDLIBS) -o $@
