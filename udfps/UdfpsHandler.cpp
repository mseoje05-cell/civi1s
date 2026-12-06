/*
 * Copyright (C) 2022 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.xiaomi_sm8350"

#include <android-base/logging.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>

#include "UdfpsHandler.h"

// Fingerprint hwmodule commands
#define COMMAND_NIT 10
#define PARAM_NIT_UDFPS 1
#define PARAM_NIT_NONE 0

// Touchscreen and HBM
#define FOD_HBM_PATH "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/fod_hbm"
#define FOD_STATUS_PATH "/sys/devices/virtual/touch/tp_dev/fod_status"
#define FOD_UI_PATH "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/fod_ui"
#define FOD_PRESS_STATUS_PATH "/sys/class/touch/touch_dev/fod_press_status"

// Xiaomi touch feature ioctl (Synaptics TCM / Xiaomi touch driver)
#define TOUCH_DEV_PATH "/dev/xiaomi-touch"
#define TOUCH_ID 0
#define TOUCH_MAGIC 0x5400
#define SET_CUR_VALUE 0
#define TOUCH_IOC_SETMODE (TOUCH_MAGIC + SET_CUR_VALUE)
#define TOUCH_FOD_ENABLE 10
#define TOUCH_FODICON_ENABLE 16

// Xiaomi mi_disp Local HBM control (SM7325 / zijin)
#define DISP_PARAM_PATH "/sys/class/mi_display/disp-DSI-0/disp_param"
#define DISP_PARAM_LHBM_ON "9 1"
#define DISP_PARAM_LHBM_OFF "9 0"

#define FOD_HBM_OFF 0
#define FOD_HBM_ON 1
#define FOD_STATUS_OFF 0
#define FOD_STATUS_ON 1

#define COMMAND_FOD_PRESS_STATUS 1
#define PARAM_FOD_PRESSED 1
#define PARAM_FOD_RELEASED 0

template <typename T>
static void set(const std::string& path, const T& value) {
    std::ofstream file(path);
    if (!file.is_open()) {
        LOG(ERROR) << "failed to open " << path << " for writing";
        return;
    }
    file << value;
    if (file.fail()) {
        LOG(ERROR) << "failed to write to " << path;
    }
}

static int setTouchMode(int mode, int value) {
    int fd = open(TOUCH_DEV_PATH, O_RDWR);
    if (fd < 0) {
        int err = errno;
        LOG(ERROR) << "failed to open " << TOUCH_DEV_PATH << ", err=" << err << " ("
                   << strerror(err) << ")";
        return -err;
    }
    int arg[16] = {TOUCH_ID, mode, value};
    int rc = ioctl(fd, TOUCH_IOC_SETMODE, arg);
    if (rc < 0) {
        int err = errno;
        LOG(ERROR) << "ioctl TOUCH_IOC_SETMODE mode=" << mode << " value=" << value
                   << " failed, err=" << err << " (" << strerror(err) << ")";
        close(fd);
        return -err;
    }
    LOG(INFO) << "setTouchMode mode=" << mode << " value=" << value << " rc=" << rc;
    close(fd);
    return rc;
}

static bool readBool(int fd) {
    char c;
    int rc;

    rc = lseek(fd, 0, SEEK_SET);
    if (rc) {
        LOG(ERROR) << "failed to seek fd, err: " << rc;
        return false;
    }

    rc = read(fd, &c, sizeof(char));
    if (rc != 1) {
        LOG(ERROR) << "failed to read bool from fd, err: " << rc;
        return false;
    }

    return c != '0';
}

class XiaomiUdfpsHandler : public UdfpsHandler {
  public:
    void init(fingerprint_device_t* device) {
        mDevice = device;
        mUseMiDisp = (access(DISP_PARAM_PATH, F_OK) == 0);
        LOG(INFO) << "UdfpsHandler init: mUseMiDisp=" << mUseMiDisp;

        if (mUseMiDisp) {
            int rcFod = setTouchMode(TOUCH_FOD_ENABLE, 1);
            int rcIcon = setTouchMode(TOUCH_FODICON_ENABLE, 1);
            LOG(INFO) << "UdfpsHandler init mi_disp touch FOD: enable=" << rcFod
                      << ", icon=" << rcIcon;
            return;
        }

        std::thread([this]() {
            int fodUiFd = open(FOD_UI_PATH, O_RDONLY);
            int fodPressStatusFd = open(FOD_PRESS_STATUS_PATH, O_RDONLY);
            if (fodUiFd < 0) {
                LOG(ERROR) << "failed to open fodUiFd, err: " << fodUiFd;
                return;
            }

            if (fodPressStatusFd < 0) {
                LOG(ERROR) << "failed to open fodPressStatusFd, err: " << fodPressStatusFd;
                return;
            }

            struct pollfd fds[2] = {
                {fodUiFd, .events = POLLERR | POLLPRI, .revents = 0},
                {fodPressStatusFd, .events = POLLERR | POLLPRI, .revents = 0},
            };

            while (true) {
                int rc = poll(fds, 2, -1);
                if (rc < 0) {
                    if (fds[0].revents & POLLERR) {
                        LOG(ERROR) << "failed to poll fodUiFd, err: " << rc;
                    }
                    if (fds[1].revents & POLLERR) {
                        LOG(ERROR) << "failed to poll fodPressStatusFd, err: " << rc;
                    }
                    continue;
                }

                if (fds[0].revents & (POLLERR | POLLPRI)) {
                    bool nitState = readBool(fodUiFd);
                    mDevice->extCmd(mDevice, COMMAND_NIT, nitState ? PARAM_NIT_UDFPS : PARAM_NIT_NONE);
                }

                if (fds[1].revents & (POLLERR | POLLPRI)) {
                    bool pressState = readBool(fodPressStatusFd);
                    mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, pressState ? PARAM_FOD_PRESSED : PARAM_FOD_RELEASED);
                }
            }
        }).detach();
    }

    void onFingerDown(uint32_t /*x*/, uint32_t /*y*/, float /*minor*/, float /*major*/) {
        if (mUseMiDisp) {
            set(DISP_PARAM_PATH, DISP_PARAM_LHBM_ON);
            usleep(25000);
            int rc = mDevice->extCmd(mDevice, COMMAND_NIT, PARAM_NIT_UDFPS);
            LOG(INFO) << "onFingerDown mi_disp LHBM on, extCmd(nit)=" << rc;
            return;
        }
        set(FOD_STATUS_PATH, FOD_STATUS_ON);
    }

    void onFingerUp() {
        if (mUseMiDisp) {
            disableMiDispLhbm();
            return;
        }
        set(FOD_STATUS_PATH, FOD_STATUS_OFF);
    }

    void onAcquired(int32_t result, int32_t vendorCode) {
        if (mUseMiDisp) {
            if (result == FINGERPRINT_ACQUIRED_GOOD) {
                disableMiDispLhbm();
            }
            return;
        }
        if (result == FINGERPRINT_ACQUIRED_GOOD) {
            set(FOD_HBM_PATH, FOD_HBM_OFF);
            set(FOD_STATUS_PATH, FOD_STATUS_OFF);
        } else if (vendorCode == 21) {
            /*
             * vendorCode = 21 waiting for finger
             * vendorCode = 22 finger down
             * vendorCode = 23 finger up
             */
            set(FOD_STATUS_PATH, FOD_STATUS_ON);
        }
    }

    void cancel() {
        if (mUseMiDisp) {
            disableMiDispLhbm();
            return;
        }
        set(FOD_STATUS_PATH, FOD_STATUS_OFF);
        set(FOD_HBM_PATH, FOD_HBM_OFF);
    }

  private:
    void disableMiDispLhbm() {
        mDevice->extCmd(mDevice, COMMAND_NIT, PARAM_NIT_NONE);
        set(DISP_PARAM_PATH, DISP_PARAM_LHBM_OFF);
    }

    fingerprint_device_t* mDevice = nullptr;
    bool mUseMiDisp = false;
};

static UdfpsHandler* create() {
    return new XiaomiUdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
