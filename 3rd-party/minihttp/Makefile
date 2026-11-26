include ../../mkenv.mk
include $(SDK_RTSMART_SRC_DIR)/libs/mk/toolchain_riscv64_musl.mk

LIB = $(RTSMART_3RD_PARTY_LIB_INSTALL_PATH)/libminihttp.a
BUILD = $(SDK_RTSMART_BUILD_DIR)/libs/3rd-party/minihttp/

CWARN := 
# CWARN += -Wall -Werror

C_CXX_FLAGS := -fopenmp -march=rv64imafdcv -mabi=lp64d -mcmodel=medany -Os $(CWARN) $(LIB_CFLAGS)
C_CXX_FLAGS += -I$(SDK_SRC_ROOT_DIR)/include -include "generated/autoconf.h"

ifeq ($(CONFIG_MINIHTTP_USE_MBEDTLS),y)
C_CXX_FLAGS += -DMINIHTTP_USE_MBEDTLS
C_CXX_FLAGS += -I$(SDK_RTSMART_SRC_DIR)/libs/3rd-party/mbedtls/mbedtls/include
C_CXX_FLAGS += -I$(SDK_RTSMART_SRC_DIR)/libs/3rd-party/mbedtls/port
C_CXX_FLAGS += -DMBEDTLS_USER_CONFIG_FILE=\"mbedtls_port_config.h\"
C_CXX_FLAGS += -I$(RTSMART_HAL_INC_INSTALL_PATH)
endif

ifeq ($(CONFIG_MINIHTTP_USE_DEBUG),y)
C_CXX_FLAGS += -D_DEBUG
endif

CFLAGS := $(C_CXX_FLAGS) -std=gnu99
CXXFLAGS := $(C_CXX_FLAGS) -std=c++20

CFILES   :=
CXXFILES += minihttp.cpp

# Fix: Ensure paths are correctly handled for the build directory
COBJS   := $(addprefix $(BUILD)/, $(CFILES:.c=.o))
CXXOBJS := $(addprefix $(BUILD)/, $(CXXFILES:.cpp=.o))

OBJS    := $(COBJS) $(CXXOBJS)
DEPS    := $(OBJS:.o=.o.d)

OBJ_DIRS := $(sort $(dir $(OBJS) $(LIB)))

.PHONY: all $(LIB)
all: $(LIB)
	@$(ECHO) [BUILD] libs 3rd-party $(DIR) done.

$(LIB): $(OBJS) | $(OBJ_DIRS)
	@echo [LD] $@
	$(Q)rm -f $@
	$(Q)$(AR) rcs $@ $(OBJS)

# Fix: Static Pattern Rule for C
$(COBJS) : $(BUILD)/%.o : %.c | $(OBJ_DIRS)
	@echo [CC] $<
	$(Q)$(CC) $(CFLAGS) -MD -MP -MF $@.d -c $< -o $@

# Fix: Static Pattern Rule for C++
$(CXXOBJS) : $(BUILD)/%.o : %.cpp | $(OBJ_DIRS)
	@echo [CXX] $<
	$(Q)$(CXX) $(CXXFLAGS) -MD -MP -MF $@.d -c $< -o $@

.PHONY: clean
clean:
	@rm -rf $(LIB) $(BUILD)

$(OBJ_DIRS):
	@$(MKDIR) -p $@

# Header install
HEADER_DIRS := 
HEADER_FILES := minihttp.h
HEADER_INSTALL := $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/minihttp

include $(SDK_RTSMART_SRC_DIR)/libs/mk/tools_install_header.mk

# Include dependencies if they exist
$(OBJS): $(SDK_SRC_ROOT_DIR)/.config

-include $(DEPS)
