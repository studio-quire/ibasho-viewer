/**
 * @file   ibashoserver.cpp
 * @brief  Running on a server without a GPU (Mesa's llvmpipe under a virtual display): a frame rate cap
 *         with a lower one while no LEAP plugin is asking anything, no web browser plugin, a
 *         texture budget that holds (avatar bakes held to 512 within it), and memory given back to the
 *         system now and then. Each is a setting, off by default; Ibasho's tools set them. And where
 *         texture memory goes, and whether textures arrive at all (IbashoAgent textureStats); and how the
 *         connection to the region fares (IbashoAgent linkStats).
 *         Written by Claude Opus 5.5, 2026-11-02, 2026-11-03, 2026-12-15 and 2026-12-17.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Ibasho viewer source code: an addition to the Second Life Viewer Source Code
 * (Linden Research, Inc.), written for Ibasho by Claude (Anthropic) models.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"
#include "ibashohooks.h"

#include "llagent.h"
#include "llcircuit.h"
#include "llface.h"
#include "llimagegl.h"
#include "llleap.h"
#include "llsdutil.h"
#include "llstartup.h"
#include "lltimer.h"
#include "llvertexbuffer.h"
#include "llviewercontrol.h"
#include "llviewerregion.h"
#include "llviewertexture.h"
#include "llviewertexturelist.h"
#include "llworld.h"
#include "message.h"

#include <mutex>

#if LL_LINUX
#include <malloc.h>
#endif

namespace ibasho
{

namespace
{
// glibc keeps memory the viewer has freed (textures, meshes, objects left behind on leaving a busy region) for
// reuse rather than handing it back, so a viewer that once saw a crowd stays that size. Every IbashoTrimMemory
// seconds, malloc_trim gives the free pages back.
void trimMemory()
{
#if LL_LINUX
    static LLCachedControl<F32> every(gSavedSettings, "IbashoTrimMemory", 0.f);
    static F64 last = 0;
    F64 now = LLTimer::getTotalSeconds();
    if (every <= 0.f || now - last < every)
    {
        return;
    }
    last = now;
    malloc_trim(0);
#endif
}
}

void limitFrameRate()
{
    // Software rendering takes every core it's given, so a frame rate cap is what leaves the machine's CPU to
    // the agent's other work. While nothing has asked the viewer anything for a while (and it isn't walking,
    // moving or teleporting), the idle rate applies: the first request after a quiet spell waits up to one idle
    // frame, and the ones after it run at the full rate.
    static LLCachedControl<F32> max_fps(gSavedSettings, "IbashoMaxFPS", 0.f);
    static LLCachedControl<F32> idle_fps(gSavedSettings, "IbashoIdleFPS", 0.f);
    static LLCachedControl<F32> idle_after(gSavedSettings, "IbashoIdleAfter", 5.f);
    static F64 last_frame_end = 0;

    F64 now = LLTimer::getTotalSeconds();
    F32 fps = max_fps;
    if (idle_fps > 0.f && (fps <= 0.f || idle_fps < fps)
        && LLStartUp::getStartupState() == STATE_STARTED
        && now - LLLeap::lastRequestSeconds() > idle_after
        && !gAgent.getAutoPilot() && !moving()
        && gAgent.getTeleportState() == LLAgent::TELEPORT_NONE)
    {
        fps = idle_fps;
    }
    if (fps > 0.f && last_frame_end > 0)
    {
        F64 wait = 1.0 / llmax(fps, 0.1f) - (now - last_frame_end);
        if (wait > 0.001)
        {
            ms_sleep((U32)(wait * 1000.0));
        }
    }
    last_frame_end = LLTimer::getTotalSeconds();
    trimMemory(); // once a frame is a good moment: nothing is being drawn
}

bool allowWebPlugin(const std::string& plugin_basename)
{
    // The CEF plugin starts Chromium processes (about half a GB, and a third of the frame rate under
    // software rendering); an agent on a server has little use for the viewer's web pages.
    return plugin_basename != "media_plugin_cef" || !gSavedSettings.getBOOL("IbashoNoWebPlugin");
}

F32 textureBudgetMB()
{
    static LLCachedControl<U32> budget(gSavedSettings, "IbashoTextureBudget", 0);
    return (F32)(U32)budget;
}

S32 textureDiscardFloor(S32 boost, S32 full_width, S32 full_height)
{
    // With a budget set (a server), avatar bakes and my own avatar's textures are held to 512 and the world's
    // textures to RenderMaxTextureResolution, whatever else asks for more. On Second Life avatars wear 2048
    // bakes, which the viewer keeps whole: bakes are never scaled down, and the head, upper and lower bakes
    // hold a loaded callback at discard 0 (for the morph masks) that keeps their desired level at 0. In London
    // City, 2026-11-03, 37 such bakes were 790 of the viewer's 1,547 MB of textures, and my own avatar's 187.
    // Sculpt maps, bump maps, selected objects and the UI keep what they need.
    if (textureBudgetMB() <= 0.f || full_width <= 0 || full_height <= 0)
        return 0;
    S32 most;
    switch (boost)
    {
    case LLGLTexture::BOOST_AVATAR:
    case LLGLTexture::BOOST_AVATAR_BAKED:
    case LLGLTexture::BOOST_AVATAR_BAKED_SELF:
    case LLGLTexture::BOOST_AVATAR_SELF:
        most = 512;
        break;
    case LLGLTexture::BOOST_NONE:
    case LLGLTexture::BOOST_TERRAIN:
    {
        static LLCachedControl<U32> max_res(gSavedSettings, "RenderMaxTextureResolution", 2048);
        most = llclamp((S32)(U32)max_res, 512, 2048);
        break;
    }
    default:
        return 0;
    }
    S32 floor = 0;
    for (S32 side = llmax(full_width, full_height); side > most; side >>= 1)
        ++floor;
    return floor;
}

// Whether textures arrive. Counting the texture list can't say: a texture that was asked for and never came stays
// in it. So downloads are counted where each one completes, by the host it was asked of, and textures where the
// viewer gives up on them (marks them missing), with why. Map tiles are left out, as missing ones are normal.
namespace
{
struct Download { S32 ok = 0, failed = 0; std::map<std::string, S32> failures; };
struct Missing { S32 count = 0; std::map<std::string, S32> reasons; };
std::mutex sTallyMutex;
std::map<std::string, Download> sDownloads;
std::map<std::string, Missing> sMissing;
S32 sMissingCount = 0;
}

std::string urlHost(const std::string& url)
{
    size_t start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos)
        authority = authority.substr(0, colon);
    return authority;
}

std::string regionAssetHost()
{
    LLViewerRegion* region = gAgent.getRegion();
    return urlHost(region ? region->getViewerAssetUrl() : std::string());
}

void noteTextureDownload(const std::string& url, bool ok, const std::string& failure)
{
    std::string host = urlHost(url);
    std::lock_guard<std::mutex> lock(sTallyMutex);
    Download& d = sDownloads[host];
    if (ok)
        d.ok++;
    else
    {
        d.failed++;
        d.failures[failure]++;
    }
}

void noteTextureMissing(const std::string& url, const std::string& failure)
{
    std::string host = url.empty() ? regionAssetHost() : urlHost(url);
    std::lock_guard<std::mutex> lock(sTallyMutex);
    sMissingCount++;
    Missing& m = sMissing[host];
    m.count++;
    m.reasons[failure.empty() ? "no HTTP failure recorded" : failure]++;
}

// Where the texture memory goes, for finding why a budget doesn't hold: the viewer's own totals and bias, then
// the fetched textures grouped by boost level (bytes of each one's GL image at its current discard level, its
// raw copies in memory), and the largest few. MB are real ones, not the doubled count the budget is measured in.
LLSD textureStats(const LLSD& data)
{
    constexpr F64 MB = 1024.0 * 1024.0;
    LLSD out;
    out["gl_texture_mb"] = (F64)LLImageGL::getTextureBytesAllocated() / MB;
    out["vertex_mb"] = (F64)LLVertexBuffer::getBytesAllocated() / MB;
    out["budget_mb"] = textureBudgetMB();
    out["free_budget_mb"] = LLViewerTexture::sFreeVRAMMegabytes;
    out["discard_bias"] = LLViewerTexture::sDesiredDiscardBias;
    out["system_memory_low"] = LLViewerTexture::isSystemMemoryLow();

    struct Group { S32 count = 0, faceless = 0, on_screen = 0, raw_count = 0; F64 bytes = 0, raw = 0; LLSD sizes; };
    std::map<S32, Group> groups;
    struct Big { F64 bytes; LLSD info; };
    std::vector<Big> biggest;
    S32 top = data.has("top") ? llclamp(data["top"].asInteger(), 0, 200) : 15;
    F64 listed = 0;
    for (const auto& image : gTextureList)
    {
        LLViewerFetchedTexture* t = image.get();
        if (!t)
            continue;
        LLImageGL* gl = t->getGLTexture();
        F64 bytes = 0;
        S32 side = 0;
        if (gl && gl->getHasGLTexture() && t->getDiscardLevel() >= 0)
        {
            S32 discard = t->getDiscardLevel();
            S32 w = llmax(t->getFullWidth() >> discard, 1);
            S32 h = llmax(t->getFullHeight() >> discard, 1);
            side = llmax(w, h);
            bytes = (F64)w * h * llmax((S32)gl->getComponents(), 1) * (gl->getUseMipMaps() ? 4.0 / 3.0 : 1.0);
        }
        S32 faces = 0;
        bool on_screen = false;
        for (U32 ch = 0; ch < LLRender::NUM_TEXTURE_CHANNELS; ++ch)
        {
            faces += t->getNumFaces(ch);
            const LLViewerTexture::ll_face_list_t* list = t->getFaceList(ch);
            for (S32 i = 0; list && i < t->getNumFaces(ch) && !on_screen; ++i)
                on_screen = (*list)[i] && (*list)[i]->mInFrustum;
        }
        F64 raw = 0;
        if (t->getRawImage())
            raw += t->getRawImage()->getDataSize();
        if (t->hasSavedRawImage() && t->getSavedRawImage())
            raw += t->getSavedRawImage()->getDataSize();
        Group& g = groups[t->getBoostLevel()];
        g.count++;
        g.bytes += bytes;
        g.raw += raw;
        g.raw_count += raw > 0;
        g.faceless += faces == 0 && t->getNumVolumes(LLRender::LIGHT_TEX) == 0;
        g.on_screen += on_screen;
        if (side > 0)
        {
            std::string key = std::to_string(side);
            g.sizes[key] = g.sizes[key].asInteger() + 1;
        }
        listed += bytes;
        if (top > 0 && bytes > 0)
        {
            LLSD info;
            info["id"] = t->getID();
            info["boost"] = t->getBoostLevel();
            info["type"] = t->getType();
            info["full"] = llsd::array(t->getFullWidth(), t->getFullHeight());
            info["side"] = side;
            info["discard"] = t->getDiscardLevel();
            info["desired"] = t->getDesiredDiscardLevel();
            info["faces"] = faces;
            info["on_screen"] = on_screen;
            info["vsize"] = t->getMaxVirtualSize();
            info["mb"] = bytes / MB;
            biggest.push_back({ bytes, info });
        }
    }
    std::sort(biggest.begin(), biggest.end(), [](const Big& a, const Big& b) { return a.bytes > b.bytes; });
    LLSD by_boost = LLSD::emptyMap();
    for (auto& [boost, g] : groups)
    {
        LLSD e;
        e["count"] = g.count;
        e["mb"] = g.bytes / MB;
        e["raw_mb"] = g.raw / MB;
        e["raw_count"] = g.raw_count;
        e["faceless"] = g.faceless;
        e["on_screen"] = g.on_screen;
        e["sizes"] = g.sizes;
        by_boost[std::to_string(boost)] = e;
    }
    out["by_boost"] = by_boost;
    out["fetched_mb"] = listed / MB;
    out["fetched_count"] = (S32)gTextureList.getNumImages();
    LLSD big = LLSD::emptyArray();
    for (size_t i = 0; i < biggest.size() && (S32)i < top; ++i)
        big.append(biggest[i].info);
    out["biggest"] = big;

    std::lock_guard<std::mutex> lock(sTallyMutex);
    LLSD downloads = LLSD::emptyMap();
    for (const auto& [host, d] : sDownloads)
    {
        LLSD e;
        e["ok"] = d.ok;
        e["failed"] = d.failed;
        LLSD failures = LLSD::emptyMap();
        for (const auto& [status, n] : d.failures)
            failures[status] = n;
        e["failures"] = failures;
        downloads[host] = e;
    }
    out["downloads"] = downloads;
    out["missing_count"] = sMissingCount;
    LLSD missing = LLSD::emptyMap();
    for (const auto& [host, m] : sMissing)
    {
        LLSD e;
        e["count"] = m.count;
        LLSD reasons = LLSD::emptyMap();
        for (const auto& [reason, n] : m.reasons)
            reasons[reason] = n;
        e["reasons"] = reasons;
        missing[host] = e;
    }
    out["missing_by_host"] = missing;
    return out;
}

// How the connection to the region fares. A region talks to the viewer two ways: its UDP circuit (movement,
// objects, chat and IMs both ways, and a ping each way every 5 s) and its event queue, an HTTP request the region
// holds open until it has something to send (teleports, region crossings, group chat, land). The viewer gives up on
// my region, and logs out with "This region may be experiencing trouble", when its circuit has had no ping answered
// for 100 s (llstartup.cpp's circuit_timeout) or its event queue fails 16 times in a row (lleventpoll.cpp). Neither
// was visible from outside: so each circuit's silence and its last answered ping, the reliable messages it never
// acknowledged, and each event queue's failures in a row with the last one, for my region and its neighbours.
namespace
{
constexpr F64 CIRCUIT_TIMEOUT = 100.;   // llstartup.cpp

struct Poll
{
    S32 poll = 0, answers = 0, failures = 0, in_a_row = 0, give_up_at = 0;
    std::string last_failure;
    F64 last_failure_at = -1., last_failure_held = 0., last_answer_at = -1.;
    F32 waits_left = 0.f;
    bool ended = false, gave_up = false;
};
// The event poll's coroutines report from the main thread as far as can be seen, but they hand their work to the
// main loop's queue as if they might not, so this is guarded anyway.
std::mutex sPollMutex;
std::map<std::string, Poll> sPolls;

LLSD regionLink(LLViewerRegion* region, F64 now, F64 message_now)
{
    const LLHost& host = region->getHost();
    std::string key = host.getIPandPort();
    LLSD out;
    out["name"] = region->getName();
    out["host"] = key;

    LLSD udp;
    LLCircuitData* circuit = gMessageSystem->mCircuitInfo.findCircuit(host);
    udp["circuit"] = circuit != nullptr;
    if (circuit)
    {
        // A circuit's clock starts when it's made: before its first packet or answered ping, count from then.
        F64 age = circuit->getAgeInSeconds();
        F64 last_in = circuit->getLastPacketInTime().value();
        udp["quiet_s"] = last_in > 0. ? llmin(message_now - last_in, age) : age;
        auto answered = pingsAnswered().find(key);
        udp["ping_answered_s"] = answered == pingsAnswered().end() ? age : llmin(message_now - answered->second, age);
        udp["gives_up_s"] = CIRCUIT_TIMEOUT;
        udp["ping_ms"] = (S32)circuit->getPingDelay().value();
        udp["unacked"] = circuit->getUnackedPacketCount();
        udp["unacked_bytes"] = circuit->getUnackedPacketBytes();
        udp["packets_in"] = (S32)circuit->getPacketsIn();
        udp["packets_out"] = (S32)circuit->getPacketsOut();
        udp["packets_lost"] = (S32)circuit->getPacketsLost();
    }
    LLSD unacknowledged = LLSD::emptyMap();
    auto sends = unacknowledgedSends().find(key);
    if (sends != unacknowledgedSends().end())
    {
        for (const auto& [name, n] : sends->second)
            unacknowledged[name] = n;
    }
    udp["unacknowledged"] = unacknowledged;
    out["udp"] = udp;

    LLSD queue;
    std::lock_guard<std::mutex> lock(sPollMutex);
    auto it = sPolls.find(key);
    if (it == sPolls.end())
    {
        queue["state"] = "none";
    }
    else
    {
        const Poll& p = it->second;
        queue["state"] = p.gave_up ? "gave_up" : p.ended ? "ended" : "polling";
        queue["answers"] = p.answers;
        queue["failures"] = p.failures;
        queue["in_a_row"] = p.in_a_row;
        if (p.last_answer_at >= 0.)
            queue["last_answer_s"] = now - p.last_answer_at;
        if (p.last_failure_at >= 0.)
        {
            queue["last_failure"] = p.last_failure;
            queue["last_failure_s"] = now - p.last_failure_at;
            queue["last_failure_held_s"] = p.last_failure_held;
        }
        if (p.in_a_row)
        {
            queue["give_up_at"] = p.give_up_at;
            queue["waits_left_s"] = p.waits_left;
        }
    }
    out["event_queue"] = queue;
    return out;
}
}

void noteEventPollStart(const std::string& region_host, S32 poll)
{
    std::lock_guard<std::mutex> lock(sPollMutex);
    Poll& p = sPolls[region_host];
    p.poll = poll;
    p.in_a_row = 0;
    p.ended = p.gave_up = false;
}

void noteEventPollAnswer(const std::string& region_host, S32 poll)
{
    std::lock_guard<std::mutex> lock(sPollMutex);
    Poll& p = sPolls[region_host];
    if (p.poll != poll)
        return;
    p.answers++;
    p.in_a_row = 0;
    p.last_answer_at = LLTimer::getElapsedSeconds();
}

void noteEventPollFailure(const std::string& region_host, S32 poll, const std::string& failure, F64 held_s,
                          S32 in_a_row, S32 give_up_at, F32 waits_left_s)
{
    std::lock_guard<std::mutex> lock(sPollMutex);
    Poll& p = sPolls[region_host];
    if (p.poll != poll)
        return;
    p.failures++;
    p.in_a_row = in_a_row;
    p.give_up_at = give_up_at;
    p.waits_left = waits_left_s;
    p.last_failure = failure;
    p.last_failure_held = held_s;
    p.last_failure_at = LLTimer::getElapsedSeconds();
}

void noteEventPollEnd(const std::string& region_host, S32 poll, bool gave_up)
{
    std::lock_guard<std::mutex> lock(sPollMutex);
    Poll& p = sPolls[region_host];
    if (p.poll != poll)
        return;
    p.ended = true;
    p.gave_up = gave_up;
}

LLSD linkStats(const LLSD&)
{
    LLSD out;
    LLViewerRegion* here = gAgent.getRegion();
    if (!here || !gMessageSystem)
        return out;
    F64 now = LLTimer::getElapsedSeconds();
    F64 message_now = LLMessageSystem::getMessageTimeSeconds().value();
    out["region"] = regionLink(here, now, message_now);
    LLSD neighbours = LLSD::emptyArray();
    for (LLViewerRegion* region : LLWorld::getInstance()->getRegionList())
    {
        if (region != here)
            neighbours.append(regionLink(region, now, message_now));
    }
    out["neighbours"] = neighbours;
    out["resent"] = (S32)gMessageSystem->mResentPackets;
    return out;
}

}
