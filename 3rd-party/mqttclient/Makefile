.NOTPARALLEL:

include ../../mkenv.mk
include $(SDK_RTSMART_SRC_DIR)/libs/mk/toolchain_riscv64_musl.mk

include $(SDK_RTSMART_SRC_DIR)/libs/mk/librtsmart_hal.mk
include $(SDK_RTSMART_SRC_DIR)/libs/mk/lib3rdparty.mk

DIR = $(shell basename `pwd`)
LOCAL_SRC_DIR = mqttclient
LIB = $(RTSMART_3RD_PARTY_LIB_INSTALL_PATH)/lib$(DIR).a
BUILD =  $(SDK_RTSMART_BUILD_DIR)/libs/3rd-party/mqttclient

MQTT_PLATFORM = linux

SRC_DIRS :=

CFILES :=
CFILES_EXCLUDE :=
CFLAGS :=

CFILES += $(wildcard $(LOCAL_SRC_DIR)/common/*.c)
CFILES += $(wildcard $(LOCAL_SRC_DIR)/mqtt/*.c)
CFILES += $(wildcard $(LOCAL_SRC_DIR)/mqttclient/*.c)
CFILES += $(wildcard $(LOCAL_SRC_DIR)/network/*.c)
CFILES += $(wildcard $(LOCAL_SRC_DIR)/platform/$(MQTT_PLATFORM)/*.c)

CFLAGS += -I$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/

ifeq ($(CONFIG_MQTT_NETWORK_ENABLE_TYPE_TLS), y)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/network/mbedtls/library/*.c)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/network/mbedtls/wrapper/*.c)

	CFLAGS += -I$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)
	CFLAGS += -I$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/mbedtls/wrapper
else
	CFLAGS += -DMQTT_NETWORK_TYPE_NO_TLS
endif

ifeq ($(CONFIG_MQTT_LOG_IS_SALOF), y)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/common/log/*.c)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/common/log/arch/$(MQTT_PLATFORM)/*.c)

	CFLAGS += -I$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/log
	CFLAGS += -DMQTT_LOG_IS_SALOF
endif

ifeq ($(CONFIG_RTSMART_LIBS_MQTTCLIENT_ENABLE_TESTS), y)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/example/ali/*.c)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/example/baidu/*.c)
	CFILES += $(wildcard $(LOCAL_SRC_DIR)/example/onenet/*.c)
#	CFILES += $(wildcard $(LOCAL_SRC_DIR)/example/emqx/*.c)
endif


CXXFILES :=
CXXFILES_EXCLUDE :=
CXXFLAGS :=

CWARN := 

CFLAGS += -std=gnu99 -fopenmp -march=rv64imafdcv -mabi=lp64d -mcmodel=medany $(CWARN) 

CFILES_ALL        = $(foreach dir, $(SRC_DIRS), $(wildcard $(dir)/*.c))
CXXFILES_ALL      = $(foreach dir, $(SRC_DIRS), $(wildcard $(dir)/*.cpp))

CFILES      += $(filter-out $(CFILES_EXCLUDE), $(CFILES_ALL))
CXXFILES    += $(filter-out $(CXXFILES_EXCLUDE), $(CXXFILES_ALL))

COBJS		:= $(patsubst %, $(BUILD)/%, $(CFILES:.c=.o))
CXXOBJS		:= $(patsubst %, $(BUILD)/%, $(CXXFILES:.cpp=.o))

OBJS	:= $(COBJS) $(CXXOBJS)
DEPS    := $(OBJS:.o=.o.d)

OBJ_DIRS := $(sort $(dir $(OBJS) $(LIB)))

ELF_OUTPUT_DIR := $(RTSMART_LIBS_3RD_PARTY_ELF_INSTALL_PATH)/mqtt/

MQTT_EXAMPLE_CFLAGS := -march=rv64imafdcv -mabi=lp64d -mcmodel=medany
MQTT_EXAMPLE_CFLAGS += -std=gnu99 -fdata-sections -ffunction-sections
MQTT_EXAMPLE_CFLAGS += -T ./link.lds --static -Wl,--gc-sections

MQTT_EXAMPLE_CFLAGS += -I$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/

MQTT_EXAMPLE_CFLAGS += -I$(SDK_SRC_ROOT_DIR)/include/generated
MQTT_EXAMPLE_CFLAGS += $(LIB_CFLAGS)

example_dirs := 
example_dirs += ali baidu onenet
# example_dirs += emqx

PREPARE_STAMP := $(BUILD)/.prepare_done

.PHONY: all $(LIB)
all: check_path $(PREPARE_STAMP) $(LIB) build_example
	@$(ECHO) [BUILD] libs 3rd-party $(DIR) done.

$(PREPARE_STAMP): | $(OBJ_DIRS)
	@mkdir -p $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/

	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/common/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/mqtt/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/mqttclient/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/network/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/platform/$(MQTT_PLATFORM)/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
	@cp -rp ./mqtt_config.h $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/

ifeq ($(CONFIG_MQTT_LOG_IS_SALOF), y)
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/common/log/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/
endif

ifeq ($(CONFIG_MQTT_NETWORK_ENABLE_TYPE_TLS), y)
	@mkdir -p $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/mbedtls/wrapper
	@cp -rp $(wildcard $(LOCAL_SRC_DIR)/network/mbedtls/wrapper/*.h) $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/mbedtls/wrapper/

	@cp -rp $(LOCAL_SRC_DIR)/network/mbedtls/include/mbedtls/ $(RTSMART_3RD_PARTY_INC_INSTALL_PATH)/mqttclient/mbedtls/include/
endif

.PHONY: build_example
build_example: check_path $(LIB)
ifeq ($(CONFIG_RTSMART_LIBS_MQTTCLIENT_ENABLE_TESTS), y)
	@mkdir -p $(ELF_OUTPUT_DIR)
	@$(foreach obj,$(example_dirs),\
	echo [LD] mqtt_example_$(obj) &&\
	$(CC) $(MQTT_EXAMPLE_CFLAGS) $(patsubst %.c, $(BUILD)/%.o, $(wildcard $(LOCAL_SRC_DIR)/example/$(obj)/$(obj).c)) -o $(ELF_OUTPUT_DIR)/mqtt_example_$(obj) $(LIB) $(LDFLAGS) &&\
	$(STRIP) $(ELF_OUTPUT_DIR)/mqtt_example_$(obj);)
endif

$(LIB): $(OBJS) | $(OBJ_DIRS)
	@echo [LD] $@
	$(Q)rm -f $@
	$(Q)$(AR) rcs $@ $^

$(COBJS) : $(BUILD)/%.o : %.c | $(OBJ_DIRS)
	@echo [CC] $<
	$(Q)$(CC) $(CFLAGS) -MD -MP -MF $@.d -c $< -o $@

$(CXXOBJS) : $(BUILD)/%.o : %.cpp | $(OBJ_DIRS)
	@echo [CXX] $<
	$(Q)$(CXX) $(CXXFLAGS) -MD -MP -MF $@.d -c $< -o $@

.PHONY: clean
clean:
	@rm -rf $(LIB) $(OBJS) $(DEPS) $(PREPARE_STAMP)

.PHONY: check_path
check_path:
	@if [ -z "$(RTSMART_3RD_PARTY_LIB_INSTALL_PATH)" ]; then \
		echo "Error: RTSMART_3RD_PARTY_LIB_INSTALL_PATH is not set"; \
		exit 1; \
	fi
	@if [ ! -d "$(RTSMART_3RD_PARTY_LIB_INSTALL_PATH)" ]; then \
		mkdir -p "$(RTSMART_3RD_PARTY_LIB_INSTALL_PATH)"; \
	fi
	@if [ -z "$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)" ]; then \
		echo "Error: RTSMART_3RD_PARTY_INC_INSTALL_PATH is not set"; \
		exit 1; \
	fi
	@if [ ! -d "$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)" ]; then \
		mkdir -p "$(RTSMART_3RD_PARTY_INC_INSTALL_PATH)"; \
	fi

$(OBJ_DIRS):
	@echo [MKDIR] $@
	@$(MKDIR) -p $@

$(OBJS): $(SDK_SRC_ROOT_DIR)/.config

-include $(DEPS)
