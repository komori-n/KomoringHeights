# Invoke from source/: make -f engine/user-engine/wasm/Makefile wasm COMPILER=em++ TARGET_CPU=OTHER
include Makefile

WASM_DIR := engine/user-engine/wasm
WASM_OUT ?= $(WASM_DIR)/out
WASM_OBJDIR := $(WASM_OUT)/obj
WASM_TARGET := $(WASM_OUT)/kh.js
WASM_BINARY := $(WASM_OUT)/kh.wasm
WASM_CONFIG := $(WASM_OBJDIR)/.build-config
WASM_SOURCES := $(filter-out main.cpp,$(SOURCES)) $(WASM_DIR)/adapter.cpp
WASM_OBJECTS := $(addprefix $(WASM_OBJDIR)/,$(WASM_SOURCES:.cpp=.o))
WASM_FLAGS := -pthread -include $(WASM_DIR)/compat.hpp
WASM_LINK_FLAGS := -pthread -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createKh \
	-sENVIRONMENT=worker,node -sINVOKE_RUN=0 --no-entry -sPTHREAD_POOL_SIZE=8 \
	-sSTACK_SIZE=8388608 -sDEFAULT_PTHREAD_STACK_SIZE=8388608 -sALLOW_MEMORY_GROWTH=1 \
	-sMAXIMUM_MEMORY=4294967296 \
	-sINCOMING_MODULE_JS_API='["locateFile","print","printErr","mainScriptUrlOrBlob","thisProgram","arguments"]' \
	-sEXPORTED_FUNCTIONS=_kh_command,_malloc,_free -sEXPORTED_RUNTIME_METHODS=ccall \
	--pre-js $(WASM_DIR)/shim.js

.PHONY: wasm FORCE_WASM_BUILD_CONFIG
wasm: $(WASM_TARGET) $(WASM_BINARY)
	cp $(WASM_DIR)/engine.json $(WASM_OUT)/engine.json
	cp ../Copying.txt $(WASM_OUT)/LICENSE.txt

FORCE_WASM_BUILD_CONFIG:
$(WASM_CONFIG): FORCE_WASM_BUILD_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' 'COMPILER=$(COMPILER)' 'CPPFLAGS=$(CPPFLAGS)' 'INCLUDE=$(INCLUDE)' \
		'WASM_FLAGS=$(WASM_FLAGS)' 'WASM_LINK_FLAGS=$(WASM_LINK_FLAGS)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(WASM_TARGET) $(WASM_BINARY) &: $(WASM_OBJECTS) $(WASM_DIR)/shim.js $(WASM_CONFIG)
	@mkdir -p $(dir $@)
	$(COMPILER) $(WASM_OBJECTS) -o $(WASM_TARGET) $(WASM_LINK_FLAGS)

$(WASM_OBJDIR)/%.o: %.cpp $(WASM_DIR)/compat.hpp $(WASM_CONFIG)
	@mkdir -p $(dir $@)
	$(COMPILER) $(CPPFLAGS) $(INCLUDE) $(WASM_FLAGS) -o $@ -c $<

-include $(WASM_OBJECTS:.o=.d)
