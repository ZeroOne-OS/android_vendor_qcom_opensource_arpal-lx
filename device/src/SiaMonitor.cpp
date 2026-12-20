/*
 * Copyright (c) 2026 The ZeroOne OS Project
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#define LOG_TAG "PAL: SiaMonitor"

#include "SiaMonitor.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <cutils/properties.h>
#include <expat.h>
#include <tinyalsa/asoundlib.h>

#include "ResourceManager.h"
#include "Session.h"
#include "SessionAlsaUtils.h"
#include "Speaker.h"
#include "Stream.h"
#include "kvh2xml.h"

namespace {

constexpr const char *kConfigPaths[] = {
    "/odm/etc/sixth_wrapper_cfg.xml",
    "/vendor/etc/sixth_wrapper_cfg.xml",
};
constexpr const char *kSmartPaTypePath = "/sys/kernel/smartpa/smartpa_type";

constexpr int kMaxChannels = 8;
constexpr int kMaxVddLevels = 20;
/* Defaults the stock code fills every table level with before parsing. */
constexpr uint32_t kDefaultRatio = 100;
constexpr uint32_t kDefaultSthresh = 7000000;
/* Used when the battery node cannot be read, as in the stock code (uV). */
constexpr int kFallbackVdd = 3300000;

/* The stock timer: first tick 50 ms after the speaker starts, then every 10 s. */
constexpr auto kFirstTick = std::chrono::milliseconds(50);
constexpr auto kTickInterval = std::chrono::seconds(10);

/* SIA algorithm messages carried in MODULE_SP parameters. */
constexpr uint8_t kMsgHocRatio = 0x38;
constexpr uint8_t kMsgVdd = 0x39;
constexpr uint8_t kMsgPilotTone = 0x3d;
constexpr uint32_t kParamCh01 = 0x1800ea03;
constexpr uint32_t kParamCh23 = 0x1800ea0a;
constexpr uint32_t kParamCh45 = 0x1800ea0b;

/* "Sipa Status" bit 0: the amp's I/V sense is invalid, it needs the pilot tone. */
constexpr long kPaStatusIvInvalid = 0x1;

enum VddOpt {
    VDD_OPT_RATIO = 0,
    VDD_OPT_STHRESH = 1,
    VDD_OPT_BOTH = 2,
};

struct VddLevel {
    uint32_t threshold;
    uint32_t ratio[kMaxChannels];
    uint32_t sthresh[kMaxChannels];
};

struct Config {
    std::string prefix[kMaxChannels];
    uint32_t channels = 0;
    bool timer = false;
    bool algoValSet = false;
    bool lpProtect = false;
    bool hpf = false;
    bool vdd = false;
    std::string batteryNode;
    uint32_t vddStep = 0;
    int vddOpt = VDD_OPT_RATIO;
    VddLevel levels[kMaxVddLevels];
    int numLevels = 0;
};

struct ParseState {
    Config *cfg;
    bool inVdd = false;
};

const char *attr(const XML_Char **attrs, const char *name)
{
    for (int i = 0; attrs[i] && attrs[i + 1]; i += 2) {
        if (!strcmp(attrs[i], name))
            return attrs[i + 1];
    }
    return nullptr;
}

bool attrEnabled(const XML_Char **attrs)
{
    const char *v = attr(attrs, "enable");
    return v && atoi(v) != 0;
}

void parseList(const char *value, uint32_t *out)
{
    std::string copy(value);
    char *save = nullptr;
    char *tok = strtok_r(&copy[0], ",", &save);
    for (int ch = 0; tok && ch < kMaxChannels; ch++) {
        out[ch] = (uint32_t)strtoul(tok, nullptr, 10);
        tok = strtok_r(nullptr, ",", &save);
    }
}

void XMLCALL startTag(void *userData, const XML_Char *tag, const XML_Char **attrs)
{
    ParseState *st = static_cast<ParseState *>(userData);
    Config *cfg = st->cfg;

    if (!strcmp(tag, "value_map")) {
        if (!st->inVdd || cfg->numLevels >= kMaxVddLevels)
            return;
        VddLevel &level = cfg->levels[cfg->numLevels++];
        const char *v = attr(attrs, "threshold");
        if (v)
            level.threshold = (uint32_t)strtoul(v, nullptr, 10);
        if ((v = attr(attrs, "ratio_value")))
            parseList(v, level.ratio);
        if ((v = attr(attrs, "sthresh")))
            parseList(v, level.sthresh);
        return;
    }
    if (strcmp(tag, "config_element"))
        return;

    const char *name = attr(attrs, "name");
    if (!name)
        return;
    if (!strcmp(name, "sipa_ctl_prefix")) {
        for (int ch = 0; ch < kMaxChannels; ch++) {
            char key[16];
            snprintf(key, sizeof(key), "spkr_%d_ctl", ch);
            const char *v = attr(attrs, key);
            if (v)
                cfg->prefix[ch] = v;
        }
    } else if (!strcmp(name, "vdd")) {
        st->inVdd = true;
        cfg->vdd = attrEnabled(attrs);
        const char *v = attr(attrs, "battery_node");
        if (v)
            cfg->batteryNode = v;
        if ((v = attr(attrs, "vdd_step")))
            cfg->vddStep = (uint32_t)strtoul(v, nullptr, 10);
        if ((v = attr(attrs, "opt")))
            cfg->vddOpt = (int)atol(v);
    } else if (!strcmp(name, "channel")) {
        const char *v = attr(attrs, "num");
        if (v)
            cfg->channels = (uint32_t)strtoul(v, nullptr, 10);
    } else if (!strcmp(name, "timer_cfg")) {
        cfg->timer = attrEnabled(attrs);
    } else if (!strcmp(name, "algo_val_set")) {
        cfg->algoValSet = attrEnabled(attrs);
    } else if (!strcmp(name, "lp_protect_cfg")) {
        cfg->lpProtect = attrEnabled(attrs);
    } else if (!strcmp(name, "hpf")) {
        cfg->hpf = attrEnabled(attrs);
    }
}

void XMLCALL endTag(void *userData, const XML_Char *tag)
{
    ParseState *st = static_cast<ParseState *>(userData);

    if (!strcmp(tag, "config_element"))
        st->inVdd = false;
}

bool loadConfig(Config &cfg)
{
    for (auto &level : cfg.levels) {
        level.threshold = 0;
        for (int ch = 0; ch < kMaxChannels; ch++) {
            level.ratio[ch] = kDefaultRatio;
            level.sthresh[ch] = kDefaultSthresh;
        }
    }

    for (const char *path : kConfigPaths) {
        FILE *fp = fopen(path, "r");
        if (!fp)
            continue;

        XML_Parser parser = XML_ParserCreate(nullptr);
        if (!parser) {
            fclose(fp);
            return false;
        }
        ParseState st;
        st.cfg = &cfg;
        XML_SetUserData(parser, &st);
        XML_SetElementHandler(parser, startTag, endTag);

        bool ok = true;
        char buf[1024];
        size_t n;
        do {
            n = fread(buf, 1, sizeof(buf), fp);
            if (XML_Parse(parser, buf, (int)n, n == 0) == XML_STATUS_ERROR) {
                PAL_ERR(LOG_TAG, "%s: parse error at line %lu: %s", path,
                        (unsigned long)XML_GetCurrentLineNumber(parser),
                        XML_ErrorString(XML_GetErrorCode(parser)));
                ok = false;
                break;
            }
        } while (n > 0);
        XML_ParserFree(parser);
        fclose(fp);

        if (ok) {
            if (cfg.channels > kMaxChannels)
                cfg.channels = kMaxChannels;
            PAL_INFO(LOG_TAG, "%s: ch %u timer %d algo %d vdd %d (node %s step %u opt %d levels %d)",
                     path, cfg.channels, cfg.timer, cfg.algoValSet, cfg.vdd,
                     cfg.batteryNode.c_str(), cfg.vddStep, cfg.vddOpt, cfg.numLevels);
            if (cfg.lpProtect || cfg.hpf)
                PAL_INFO(LOG_TAG, "lp_protect_cfg/hpf are enabled but not implemented");
        }
        return ok;
    }
    PAL_INFO(LOG_TAG, "no sixth_wrapper_cfg.xml, monitor off");
    return false;
}

bool isSiaSmartPa()
{
    char buf[32] = {0};
    FILE *fp = fopen(kSmartPaTypePath, "r");

    if (!fp)
        return false;
    if (!fgets(buf, sizeof(buf), fp))
        buf[0] = '\0';
    fclose(fp);
    buf[strcspn(buf, "\n")] = '\0';
    return !strcmp(buf, "sia91xx");
}

/* Channel byte and parameter id of a SIA channel, as the stock code maps them. */
void channelRoute(uint32_t ch, uint8_t *chByte, uint32_t *paramId)
{
    *chByte = 0;
    *paramId = kParamCh01;
    if (ch <= 1) {
        *chByte = (uint8_t)ch;
    } else if (ch <= 3) {
        *chByte = (uint8_t)(ch - 2);
        *paramId = kParamCh23;
    } else if (ch <= 5) {
        *chByte = (uint8_t)(ch - 4);
        *paramId = kParamCh45;
    }
}

struct Target {
    struct mixer *mixer = nullptr;
    int pcm = -1;
    uint32_t miid = 0;
};

/* Finds MODULE_SP in the graph of an active speaker stream. Call with the active stream lock held. */
bool resolveTarget(std::shared_ptr<ResourceManager> rm, Target &t)
{
    std::shared_ptr<Device> speaker = Speaker::getObject();
    std::vector<Stream *> streams;
    std::string backEnd;
    struct mixer *mixer = nullptr;

    if (!speaker)
        return false;
    rm->getBackendName(PAL_DEVICE_OUT_SPEAKER, backEnd);
    if (backEnd.empty())
        return false;
    if (rm->getVirtualAudioMixer(&mixer) || !mixer)
        return false;
    if (rm->getActiveStream_l(streams, speaker) || streams.empty())
        return false;

    for (Stream *s : streams) {
        Session *session = nullptr;
        if (!s)
            continue;
        s->getAssociatedSession(&session);
        if (!session)
            continue;
        int pcm = session->getFrontEndId(RX_HOSTLESS);
        if (pcm < 0)
            continue;
        uint32_t miid = 0;
        if (SessionAlsaUtils::getModuleInstanceId(mixer, pcm, backEnd.c_str(),
                                                  MODULE_SP, &miid) == 0 && miid) {
            t.mixer = mixer;
            t.pcm = pcm;
            t.miid = miid;
            return true;
        }
    }
    return false;
}

/* Sends one SIA message as a MODULE_SP parameter, framed as the stock set_param_to_adsp does. */
int sendMsg(const Target &t, uint32_t paramId, const uint8_t *msg, size_t len)
{
    uint32_t paramSize = (uint32_t)((len + 3) & ~(size_t)3);
    size_t total = (16 + paramSize + 7) & ~(size_t)7;
    std::vector<uint8_t> buf(total, 0);

    memcpy(&buf[0], &t.miid, sizeof(uint32_t));
    memcpy(&buf[4], &paramId, sizeof(uint32_t));
    memcpy(&buf[8], &paramSize, sizeof(uint32_t));
    memcpy(&buf[16], msg, len);
    return SessionAlsaUtils::setMixerParameter(t.mixer, t.pcm, buf.data(), (int)buf.size());
}

int sendHocRatio(const Target &t, uint32_t ch, uint32_t ratio)
{
    uint8_t msg[16] = {0};
    uint32_t paramId;
    const float a = 1.0f, b = 0.02f;
    const uint16_t len = 12;

    channelRoute(ch, &msg[0], &paramId);
    msg[1] = kMsgHocRatio;
    memcpy(&msg[2], &len, sizeof(len));
    memcpy(&msg[4], &a, sizeof(a));
    memcpy(&msg[8], &b, sizeof(b));
    if (ratio > kDefaultRatio)
        ratio = kDefaultRatio;
    memcpy(&msg[12], &ratio, sizeof(ratio));
    return sendMsg(t, paramId, msg, sizeof(msg));
}

int sendSthresh(const Target &t, uint32_t ch, uint32_t sthresh)
{
    uint8_t msg[28];
    uint32_t paramId;
    const uint16_t len = 24;

    /* The fields after the threshold stay 0xffffffff: leave them as they are. */
    memset(msg, 0xff, sizeof(msg));
    channelRoute(ch, &msg[0], &paramId);
    msg[1] = kMsgVdd;
    memcpy(&msg[2], &len, sizeof(len));
    memcpy(&msg[4], &sthresh, sizeof(sthresh));
    return sendMsg(t, paramId, msg, sizeof(msg));
}

int sendPilotTone(const Target &t, uint32_t ch)
{
    uint8_t msg[36] = {0};
    uint32_t paramId;
    const uint32_t len = 32;
    const uint16_t enable = 1;
    const float cfg[5] = {0.97f, 50.0f, 0.0f, 2.0f, 0.1f};
    const uint16_t tail[4] = {100, 100, 100, 0};

    channelRoute(ch, &msg[0], &paramId);
    msg[1] = kMsgPilotTone;
    memcpy(&msg[2], &len, sizeof(len));
    memcpy(&msg[6], &enable, sizeof(enable));
    memcpy(&msg[8], cfg, sizeof(cfg));
    memcpy(&msg[28], tail, sizeof(tail));
    return sendMsg(t, paramId, msg, sizeof(msg));
}

long readSipaCtl(struct mixer *mixer, const std::string &prefix, const char *name)
{
    std::string ctlName = prefix + " " + name;
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, ctlName.c_str());

    if (!ctl)
        return -1;
    return mixer_ctl_get_value(ctl, 0);
}

class Monitor
{
public:
    static Monitor &get()
    {
        static Monitor *m = new Monitor();
        return *m;
    }

    void start()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!ensureInit())
            return;
        if (mUsers++ == 0) {
            mPilotPending = mCfg.algoValSet;
            mNextTick = std::chrono::steady_clock::now() + kFirstTick;
            mCv.notify_all();
        }
    }

    void stop()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mEnabled || mUsers == 0)
            return;
        if (--mUsers == 0)
            mCv.notify_all();
    }

    void kick()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mEnabled || mUsers == 0)
            return;
        mNextTick = std::chrono::steady_clock::now();
        mCv.notify_all();
    }

private:
    Monitor() = default;

    /* Called with mMutex held. */
    bool ensureInit()
    {
        if (mInitDone)
            return mEnabled;
        mInitDone = true;
        if (!property_get_bool("ro.vendor.audio.sixth.monitor", false))
            return false;
        if (!isSiaSmartPa())
            return false;
        if (!loadConfig(mCfg) || !mCfg.timer || mCfg.channels == 0)
            return false;
        mEnabled = true;
        std::thread(&Monitor::loop, this).detach();
        return true;
    }

    void loop()
    {
        std::unique_lock<std::mutex> lock(mMutex);
        for (;;) {
            if (mUsers == 0) {
                mCv.wait(lock);
                continue;
            }
            if (std::chrono::steady_clock::now() < mNextTick) {
                mCv.wait_until(lock, mNextTick);
                continue;
            }
            mNextTick = std::chrono::steady_clock::now() + kTickInterval;
            bool pilot = mPilotPending;
            lock.unlock();
            bool pilotDone = tick(pilot);
            lock.lock();
            if (pilotDone)
                mPilotPending = false;
        }
    }

    /* Reads the battery voltage, smoothed the way the stock code does it. */
    uint32_t readVdd()
    {
        int vdd = kFallbackVdd;
        FILE *fp = fopen(mCfg.batteryNode.c_str(), "r");

        if (fp) {
            char buf[32] = {0};
            if (fgets(buf, sizeof(buf), fp)) {
                int v = atoi(buf);
                if (v > 0)
                    vdd = v;
            } else {
                PAL_ERR(LOG_TAG, "can not read %s", mCfg.batteryNode.c_str());
            }
            fclose(fp);
        } else if (!mVddOpenErrLogged) {
            PAL_ERR(LOG_TAG, "can not open %s: %s", mCfg.batteryNode.c_str(), strerror(errno));
            mVddOpenErrLogged = true;
        }

        if (!mAvgInit) {
            mAvgVdd = vdd;
            mAvgInit = true;
        }
        mAvgVdd = (int)((float)mAvgVdd / 2.0f + (float)vdd / 2.0f);

        int diff = mAvgVdd - (int)mLastVdd;
        if (diff < 0)
            diff = -diff;
        if ((uint32_t)diff >= mCfg.vddStep) {
            mLastVdd = (uint32_t)mAvgVdd;
            PAL_DBG(LOG_TAG, "update last vdd = %u", mLastVdd);
        }
        return mLastVdd;
    }

    /* One timer tick. Returns true once the pilot tone check has been done. */
    bool tick(bool pilot)
    {
        std::shared_ptr<ResourceManager> rm = ResourceManager::getInstance();
        bool pilotDone = false;
        Target t;

        if (!rm)
            return false;

        const VddLevel *level = nullptr;
        if (mCfg.vdd) {
            uint32_t vdd = readVdd();
            for (int i = 0; i < kMaxVddLevels; i++) {
                if (vdd >= mCfg.levels[i].threshold) {
                    level = &mCfg.levels[i];
                    break;
                }
            }
        }

        std::vector<long> paStatus;
        if (pilot) {
            struct mixer *hw = nullptr;
            if (rm->getHwAudioMixer(&hw) == 0 && hw) {
                for (uint32_t ch = 0; ch < mCfg.channels; ch++)
                    paStatus.push_back(readSipaCtl(hw, mCfg.prefix[ch], "Sipa Status"));
            }
        }

        rm->lockActiveStream();
        if (!resolveTarget(rm, t)) {
            rm->unlockActiveStream();
            return false;
        }

        if (pilot) {
            for (uint32_t ch = 0; ch < paStatus.size(); ch++) {
                if (paStatus[ch] < 0 || !(paStatus[ch] & kPaStatusIvInvalid))
                    continue;
                int ret = sendPilotTone(t, ch);
                PAL_INFO(LOG_TAG, "ch %u: I/V invalid (status 0x%lx), pilot tone on, ret %d",
                         ch, paStatus[ch], ret);
            }
            pilotDone = true;
        }

        if (level) {
            for (uint32_t ch = 0; ch < mCfg.channels; ch++) {
                int ret = 0;
                if (mCfg.vddOpt == VDD_OPT_RATIO || mCfg.vddOpt == VDD_OPT_BOTH)
                    ret |= sendHocRatio(t, ch, level->ratio[ch]);
                if (mCfg.vddOpt == VDD_OPT_STHRESH || mCfg.vddOpt == VDD_OPT_BOTH)
                    ret |= sendSthresh(t, ch, level->sthresh[ch]);
                if (ret)
                    PAL_ERR(LOG_TAG, "ch %u: set ratio/sthresh failed, ret %d", ch, ret);
            }
            if (level != mLastLevel) {
                PAL_INFO(LOG_TAG, "vdd %u uV: ratio %u/%u, sthresh %u/%u (miid 0x%x pcm %d)",
                         mLastVdd, level->ratio[0], level->ratio[1],
                         level->sthresh[0], level->sthresh[1], t.miid, t.pcm);
                mLastLevel = level;
            }
        }
        rm->unlockActiveStream();
        return pilotDone;
    }

    std::mutex mMutex;
    std::condition_variable mCv;
    bool mInitDone = false;
    bool mEnabled = false;
    int mUsers = 0;
    bool mPilotPending = false;
    std::chrono::steady_clock::time_point mNextTick;
    Config mCfg;

    /* Only the monitor thread touches these. */
    bool mAvgInit = false;
    int mAvgVdd = 0;
    uint32_t mLastVdd = 0;
    bool mVddOpenErrLogged = false;
    const VddLevel *mLastLevel = nullptr;
};

} // namespace

void SiaMonitor::onSpeakerStart()
{
    Monitor::get().start();
}

void SiaMonitor::onSpeakerStop()
{
    Monitor::get().stop();
}

void SiaMonitor::onSpeakerSessionStarted()
{
    Monitor::get().kick();
}
