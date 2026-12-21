/**
 * @file   ibashomove.cpp
 * @brief  IbashoAgent move/stop: hold the avatar's movement controls for a while, as held keys do,
 *         without needing keyboard focus. Written by Claude Opus 5.5, 2026-10-10. probeGround; and
 *         follow: keep walking after someone (2026-12-07).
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
#include "ibashocommon.h"
#include "ibashohooks.h"

#include "llagent.h"
#include "llagentcamera.h"
#include "llavatarnamecache.h"
#include "lleventapi.h"
#include "llevents.h"
#include "llsdutil.h"
#include "llsdutil_math.h"
#include "lltimer.h"
#include "llviewercontrol.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llvoavatarself.h"
#include "llworld.h"
#include "pipeline.h"

// Keys set control flags while held; the main loop sends them in AgentUpdate and clears them every
// frame (LLAgent::resetControlFlags), so we set them again from an idle callback each frame. Those
// run after the clear and before the next send. The flags reach the region exactly as keys' do, so
// scripts that took controls (vehicles) see them too.
namespace ibasho
{
namespace
{
    void replyTo(const LLSD& request, const LLSD& reply) { sendReply(reply, request); }

    constexpr F32 KEY_YAW_RATE = 90.f; // deg/s, what a held turn key gives (LLAgent::propagate)

    struct Move
    {
        U32 id = 0;
        F32 forward = 0.f, strafe = 0.f, turn = 0.f, up = 0.f; // strafe and turn: + is right
        bool run = false;
        F64 start = 0.0, end = 0.0;
        LLVector3d start_pos;
        std::shared_ptr<LLSD> done; // filled when it ends
    };

    Move sMove;
    bool sActive = false;
    U32 sNextId = 1;
    bool sHooked = false;

    S32 sign(F32 v) { return v > 0.f ? 1 : v < 0.f ? -1 : 0; }

    F32 compassHeading()
    {
        LLVector3 at = gAgent.getAtAxis();
        F32 deg = atan2f(at.mV[VX], at.mV[VY]) * RAD_TO_DEG; // 0 = north (+y), 90 = east (+x)
        return deg < 0.f ? deg + 360.f : deg;
    }

    LLSD where()
    {
        LLSD out = llsd::map("pos", ll_sd_from_vector3(gAgent.getPositionAgent()),
                             "heading", ll_round(compassHeading()),
                             "sitting", isAgentAvatarValid() && gAgentAvatarp->isSitting(),
                             "flying", gAgent.getFlying());
        if (gAgent.getRegion())
            out["region"] = gAgent.getRegion()->getName();
        return out;
    }

    void finish(const std::string& reason)
    {
        if (!sActive)
            return;
        sActive = false;
        if (sMove.run && !gAgent.getAlwaysRun())
        {
            gAgent.clearRunning();
            gAgent.sendWalkRun(false);
        }
        LLSD info = where();
        info["id"] = (S32)sMove.id;
        info["reason"] = reason;
        info["secs"] = LLTimer::getTotalSeconds().value() - sMove.start;
        info["moved"] = dist_vec(gAgent.getPositionGlobal(), sMove.start_pos);
        *sMove.done = info;
        postEvent("move_done", info);
    }

    void hold()
    {
        if (!sActive)
            return;
        if (LLTimer::getTotalSeconds() >= sMove.end)
            return finish("time");
        if (gAgent.isMovementLocked())
            return finish("locked");

        // As the key handlers do (agent_push_forward etc.), minus their camera reset, so the camera
        // stays wherever it is. Under half strength uses the nudge flags of a tapped key: slower
        // (OpenSim hands nudges to llTakeControls scripts as the full control).
        if (S32 d = sign(sMove.forward))
        {
            if (fabsf(sMove.forward) >= 0.5f)
            {
                gAgent.setControlFlags((d > 0 ? AGENT_CONTROL_AT_POS : AGENT_CONTROL_AT_NEG) | AGENT_CONTROL_FAST_AT);
                gAgentCamera.setAtKey(d);
            }
            else
            {
                gAgent.setControlFlags(d > 0 ? AGENT_CONTROL_NUDGE_AT_POS : AGENT_CONTROL_NUDGE_AT_NEG);
                gAgentCamera.setWalkKey(d);
            }
        }
        if (S32 d = -sign(sMove.strafe)) // the viewer's left is positive
        {
            if (fabsf(sMove.strafe) >= 0.5f)
                gAgent.setControlFlags((d > 0 ? AGENT_CONTROL_LEFT_POS : AGENT_CONTROL_LEFT_NEG) | AGENT_CONTROL_FAST_LEFT);
            else
                gAgent.setControlFlags(d > 0 ? AGENT_CONTROL_NUDGE_LEFT_POS : AGENT_CONTROL_NUDGE_LEFT_NEG);
            gAgentCamera.setLeftKey(d);
        }
        if (S32 d = sign(sMove.up))
        {
            gAgent.setControlFlags((d > 0 ? AGENT_CONTROL_UP_POS : AGENT_CONTROL_UP_NEG) | AGENT_CONTROL_FAST_UP);
            gAgentCamera.setUpKey(d);
        }
        if (sMove.turn != 0.f)
            gAgent.moveYaw(-sMove.turn / KEY_YAW_RATE, false); // sets the yaw flag; propagate() turns us
    }
}

// follow (2026-12-07, Claude Opus 5.5): keep walking after someone. LLAgent's own follow autopilot is one walk:
// it ends on reaching its stop distance, after 1.5 s in all of not closing in (2.5 s flying; someone walking
// away at my own pace runs that out), or when the leader leaves the object list. So an idle callback starts it
// again whenever they've moved off, and afresh every second while it runs, which zeroes its no-progress count.
// Out of view (a teleport, a logout, too far to see) the follow waits IbashoFollowLostTime for them to show up
// again, so taking their teleport offer carries on after them.
namespace
{
    constexpr F32 FOLLOW_SLACK = 1.f;     // m they may drift past the distance before I set off again
    constexpr F64 FOLLOW_AGAIN = 1.0;     // s between fresh starts of the autopilot while under way
    constexpr F64 FOLLOW_STUCK = 8.0;     // s out of reach in which I end up neither nearer nor elsewhere: stuck
    constexpr F64 FOLLOW_LOST_SAY = 4.0;  // s out of view before saying so
    constexpr F32 FOLLOW_RUN = 8.f;       // m behind the distance: run
    constexpr F32 FOLLOW_WALK = 3.f;      // m behind the distance: walk again

    struct Follow
    {
        LLUUID leader;
        bool avatar = false;
        F32 distance = 2.5f;
        bool fly = true;
        F64 start = 0.0, armed = 0.0, lost_since = 0.0;
        F64 try_since = 0.0; // while they're out of reach: where I was and how far behind when this stretch began
        LLVector3d try_pos;
        F32 try_behind = 0.f;
        bool lost_said = false, running = false, getting_up = false, was_flying = false;
    };
    Follow sFollow;
    bool sFollowing = false;
    bool sFollowHooked = false;

    LLViewerObject* followLeader()
    {
        LLViewerObject* leader = gObjectList.findObject(sFollow.leader);
        return leader && !leader->isDead() ? leader : nullptr;
    }

    LLSD followInfo()
    {
        LLSD out = llsd::map("id", sFollow.leader, "distance", sFollow.distance, "fly", sFollow.fly,
                             "secs", LLTimer::getTotalSeconds().value() - sFollow.start);
        LLAvatarName av_name;
        if (sFollow.avatar && LLAvatarNameCache::get(sFollow.leader, &av_name))
            out["name"] = av_name.getDisplayName();
        if (LLViewerObject* leader = followLeader())
        {
            const LLVector3d there = leader->getPositionGlobal();
            out["dist"] = dist_vec(there, gAgent.getPositionGlobal());
            out["pos"] = ll_sd_from_vector3(gAgent.getPosAgentFromGlobal(there));
        }
        return out;
    }

    void followWalk()
    {
        if (sFollow.running && !gAgent.getAlwaysRun())
        {
            gAgent.clearRunning();
            gAgent.sendWalkRun(false);
        }
        sFollow.running = false;
    }

    void finishFollow(const std::string& reason)
    {
        if (!sFollowing)
            return;
        sFollowing = false;
        followWalk();
        // my walk after them ends here, also when another walk replaces it: the autopilot keeps its leader
        // across a new start, and would steer that walk to them
        if (gAgent.getAutoPilot() && gAgent.getAutoPilotLeaderID() == sFollow.leader)
            gAgent.stopAutoPilot();
        LLSD info = followInfo();
        info["state"] = "ended";
        info["reason"] = reason;
        postEvent("follow", info);
    }

    void followIdle()
    {
        if (!sFollowing || !isAgentAvatarValid() || !gAgent.getRegion()
            || gAgent.getTeleportState() != LLAgent::TELEPORT_NONE)
            return;
        const F64 now = LLTimer::getTotalSeconds().value();
        if (gAgent.isMovementLocked())
            return finishFollow("locked");
        if (gAgentAvatarp->isSitting())
        {
            if (!sFollow.getting_up || now - sFollow.start > 5.0)
                finishFollow("sat");
            return;
        }
        sFollow.getting_up = false;

        LLViewerObject* leader = followLeader();
        if (!leader)
        {
            sFollow.try_since = 0.0;
            if (sFollow.lost_since == 0.0)
                sFollow.lost_since = now;
            const F64 gone = now - sFollow.lost_since;
            if (gone > (F64)gSavedSettings.getS32("IbashoFollowLostTime"))
                return finishFollow("lost");
            if (!sFollow.lost_said && gone > FOLLOW_LOST_SAY)
            {
                sFollow.lost_said = true;
                followWalk();
                LLSD info = followInfo();
                info["state"] = "lost";
                info["looking_for"] = gSavedSettings.getS32("IbashoFollowLostTime");
                postEvent("follow", info);
            }
            return;
        }
        if (sFollow.lost_said)
        {
            LLSD info = followInfo();
            info["state"] = "found";
            postEvent("follow", info);
        }
        sFollow.lost_since = 0.0;
        sFollow.lost_said = false;

        const bool piloting = gAgent.getAutoPilot();
        if (piloting && gAgent.getAutoPilotLeaderID() != sFollow.leader)
            return finishFollow("replaced"); // a walk of the viewer's own (to a seat, say)

        const LLVector3d here = gAgent.getPositionGlobal();
        const F32 behind = (F32)dist_vec(leader->getPositionGlobal(), here) - sFollow.distance;
        if (behind <= (piloting ? 0.f : FOLLOW_SLACK))
        {
            // with them. Come down if the autopilot took me up and they're on the ground.
            sFollow.try_since = 0.0;
            followWalk();
            if (gAgent.getFlying() && !sFollow.was_flying && !piloting && leader->isAvatar()
                && !static_cast<LLVOAvatar*>(leader)->mInAir)
                gAgent.setFlying(false);
            return;
        }

        if (!sFollow.running && behind > FOLLOW_RUN && !gAgent.getRunning())
        {
            gAgent.setRunning();
            gAgent.sendWalkRun(true);
            sFollow.running = true;
        }
        else if (sFollow.running && behind < FOLLOW_WALK)
        {
            followWalk();
        }
        if (!piloting || now - sFollow.armed > FOLLOW_AGAIN)
        {
            gAgent.startFollowPilot(sFollow.leader, sFollow.fly, sFollow.distance);
            sFollow.armed = now;
        }
        // Stuck: a stretch of FOLLOW_STUCK seconds that leaves me within 3 m of where it began and no nearer to
        // them. (Under someone hovering out of reach the autopilot keeps shuffling about, so standing still
        // isn't the test; and walking far without gaining is what following a walker looks like.)
        if (sFollow.try_since == 0.0 || now - sFollow.try_since > FOLLOW_STUCK)
        {
            if (sFollow.try_since != 0.0 && dist_vec(here, sFollow.try_pos) < 3.0
                && behind > sFollow.try_behind - 1.f)
                return finishFollow("stuck");
            sFollow.try_since = now;
            sFollow.try_pos = here;
            sFollow.try_behind = behind;
        }
    }
}

void endFollow(const std::string& reason)
{
    finishFollow(reason);
}

void follow(const LLSD& data)
{
    if (!isAgentAvatarValid() || !gAgent.getRegion())
        return replyTo(data, llsd::map("error", "no avatar"));
    const LLUUID id = data["id"].asUUID();
    if (id.isNull() || id == gAgentID)
        return replyTo(data, llsd::map("error", "id: an avatar or object to follow"));
    LLViewerObject* leader = gObjectList.findObject(id);
    if (!leader || leader->isDead())
        return replyTo(data, llsd::map("error", "not in view (not here, or too far to see)"));
    if (gAgent.isMovementLocked())
        return replyTo(data, llsd::map("error", "movement is locked"));

    if (sActive)
        finish("replaced");
    finishFollow("replaced");
    if (gAgent.getAutoPilot())
        gAgent.stopAutoPilot();
    if (!sFollowHooked)
    {
        sFollowHooked = true;
        onIdle(followIdle);
    }

    Follow f;
    f.leader = id;
    f.avatar = leader->isAvatar();
    if (data.has("distance"))
        f.distance = llclamp((F32)data["distance"].asReal(), 0.5f, 30.f);
    f.fly = !data.has("fly") || data["fly"].asBoolean();
    f.start = LLTimer::getTotalSeconds().value();
    f.was_flying = gAgent.getFlying();
    gAgent.clearAFK();
    if (gAgentAvatarp->isSitting())
    {
        f.getting_up = true;
        gAgent.standUp();
    }
    sFollow = f;
    sFollowing = true;

    LLSD out = followInfo();
    out["following"] = true;
    replyTo(data, out);
}

void following(const LLSD& data)
{
    LLSD out = llsd::map("following", sFollowing);
    if (sFollowing)
    {
        out = followInfo();
        out["following"] = true;
        const bool seen = followLeader() != nullptr;
        out["state"] = !seen ? "lost"
                     : out["dist"].asReal() - sFollow.distance <= FOLLOW_SLACK ? "near" : "moving";
    }
    replyTo(data, out);
}

void move(const LLSD& data)
{
    if (!isAgentAvatarValid() || !gAgent.getRegion())
        return replyTo(data, llsd::map("error", "no avatar"));
    if (gAgent.isMovementLocked())
        return replyTo(data, llsd::map("error", "movement is locked"));
    F64 secs = data.has("secs") ? data["secs"].asReal() : 1.0;
    if (!(secs > 0.0 && secs <= 600.0))
        return replyTo(data, llsd::map("error", "secs must be in (0, 600]"));
    Move m;
    m.forward = llclamp((F32)data["forward"].asReal(), -1.f, 1.f);
    m.strafe = llclamp((F32)data["strafe"].asReal(), -1.f, 1.f);
    m.up = llclamp((F32)data["up"].asReal(), -1.f, 1.f);
    m.turn = llclamp((F32)data["turn"].asReal(), -720.f, 720.f);

    if (sActive)
        finish("replaced");
    finishFollow("replaced");
    if (!sHooked)
    {
        sHooked = true;
        onIdle(hold);
    }

    gAgent.clearAFK();
    if (data.has("fly") && data["fly"].asBoolean() != gAgent.getFlying())
        gAgent.setFlying(data["fly"].asBoolean());
    if (data.has("face"))
    {
        F32 b = (F32)data["face"].asReal() * DEG_TO_RAD; // compass bearing
        gAgent.resetAxes(LLVector3(sinf(b), cosf(b), 0.f));
    }
    m.run = data["run"].asBoolean() && !gAgent.getRunning();
    if (m.run)
    {
        gAgent.setRunning();
        gAgent.sendWalkRun(true);
    }

    m.id = sNextId++;
    m.start = LLTimer::getTotalSeconds();
    m.end = m.start + secs;
    m.start_pos = gAgent.getPositionGlobal();
    m.done = std::make_shared<LLSD>();
    sMove = m;
    sActive = true;

    LLSD started = where();
    started["id"] = (S32)m.id;
    started["secs"] = secs;
    if (!data["wait"].asBoolean())
        return replyTo(data, started);
    std::shared_ptr<LLSD> done = m.done;
    deferReply(data, secs + 5.0, [done](LLSD& reply, bool expired)
    {
        if (done->isUndefined())
            return false;
        for (const auto& [k, v] : llsd::inMap(*done))
            reply[k] = v;
        return true;
    });
}

bool moving()
{
    return sActive;
}

void stopMove(const LLSD& data)
{
    bool was = sActive;
    bool was_following = sFollowing;
    finish("stop");
    finishFollow("stop");
    LLSD out = was ? *sMove.done : where();
    out["was_moving"] = was;
    out["was_following"] = was_following;
    sendReply(out, data);
}

// probeGround (2026-10-22, Claude Opus 5.5): what's underfoot at points around the avatar, so a walk can
// stop short of a drop or water. Terrain and water come from the region; "hit" is the highest object
// surface under each point, found by casting down through the pipeline's pick code, so only objects the
// viewer has loaded count. Invisible (transparent) prims count; avatars, attachments, phantom objects, grass
// and the terrain mesh are passed through (terrain is reported on its own). Standing height = max(terrain, hit).
void probeGround(const LLSD& data)
{
    LLViewerRegion* region = gAgent.getRegion();
    if (!isAgentAvatarValid() || !region)
        return replyTo(data, llsd::map("error", "no avatar"));
    if (!data["points"].isArray())
        return replyTo(data, llsd::map("error", "points: [[x, y], ...] in region coordinates"));
    if (data["points"].size() > 256)
        return replyTo(data, llsd::map("error", "at most 256 points"));
    const F32 feet = gAgentAvatarp->getPositionAgent().mV[VZ] - gAgentAvatarp->getPelvisToFoot();
    const F32 top = data.has("top") ? (F32)data["top"].asReal() : feet + 10.f;
    const F32 depth = data.has("depth") ? llclamp((F32)data["depth"].asReal(), 0.1f, 4096.f) : 40.f;
    const F32 water = region->getWaterHeight();

    LLSD points = LLSD::emptyArray();
    for (const LLSD& p : llsd::inArray(data["points"]))
    {
        LLVector3 agent = region->getPosAgentFromRegion(LLVector3((F32)p[0].asReal(), (F32)p[1].asReal(), top));
        LLSD out = llsd::map("terrain", LLWorld::getInstance()->resolveLandHeightAgent(agent), "water", water,
                             "hit", LLSD());
        LLVector4a start, end;
        start.load3(agent.mV);
        end.load3(LLVector3(agent.mV[VX], agent.mV[VY], top - depth).mV);
        for (int tries = 0; tries < 16; ++tries)
        {
            LLVector4a at;
            S32 face = -1;
            LLViewerObject* obj = gPipeline.lineSegmentIntersectInWorld(start, end, true, false, true, false, &face,
                                                                        nullptr, nullptr, &at);
            if (!obj)
                break;
            const LLPCode pcode = obj->getPCode();
            if (obj->isAvatar() || obj->getRootEdit()->isAttachment() || obj->flagPhantom()
                || pcode == LLViewerObject::LL_VO_SURFACE_PATCH || pcode == LL_PCODE_LEGACY_GRASS)
            {
                // not something to stand on: keep looking below it
                start = at;
                start.sub(LLVector4a(0.f, 0.f, 0.01f));
                if (start[2] <= end[2])
                    break;
                continue;
            }
            out["hit"] = at[2];
            break;
        }
        points.append(out);
    }
    replyTo(data, llsd::map("feet", feet, "points", points));
}
} // namespace ibasho
