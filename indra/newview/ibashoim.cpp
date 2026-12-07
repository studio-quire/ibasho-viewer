/**
 * @file   ibashoim.cpp
 * @brief  IbashoIM LEAP API: send IMs, list sessions and history, voice calls; IM, call and money events.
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
#include "llavatarnamecache.h"
#include "lleventapi.h"
#include "llfloaterreg.h"
#include "llgroupactions.h"
#include "llimview.h"
#include "message.h"
#include "llsdutil.h"
#include "llstatusbar.h"
#include "lltimer.h"
#include "lltrans.h"
#include "llviewercontrol.h"
#include "llvoicechannel.h"
#include "llvoiceclient.h"

namespace
{
const char* sessionTypeName(const LLIMModel::LLIMSession* session)
{
    if (!session)
        return "unknown";
    switch (session->mSessionType)
    {
    case LLIMModel::LLIMSession::P2P_SESSION:   return "p2p";
    case LLIMModel::LLIMSession::GROUP_SESSION: return "group";
    case LLIMModel::LLIMSession::ADHOC_SESSION: return "conference";
    default:                                    return "other";
    }
}

// ---- voice calls (2026-12-07, Claude Opus 5.5) ----
// In the stock viewer an incoming call is only a window (incoming_call) whose buttons can't be pressed over
// LEAP without the whole invitation, which is the window's key, and starting or joining a call has no LEAP
// route at all. So: an invitation is kept here from the moment its window is asked for (ibasho::onIncomingCall)
// until it's answered (ibasho::onCallResponse), `answer` presses the window's own Accept or Decline, `call` and
// `hangUp` do what the IM window's call button does, and an idle check posts the call I'm in as it changes.
struct Ringing
{
    LLSD payload;
    F64 since = 0.0;
    std::string why; // why it ended, when it was this file that declined it ("missed")
};
std::map<LLUUID, Ringing> sRinging; // by the id its IM session has (or will have, for a one-to-one call)
LLUUID sCallSession;                // the call I'm in or joining: the current voice channel, unless that's nearby voice
LLVoiceChannel* sCallChannel = nullptr; // only ever compared, never used
std::string sCallState;
LLUUID sHungUp;                     // the call IbashoIM hangUp ended, so its "ended" says it was me
bool sCallsHooked = false;
F64 sRingingChecked = 0.0;

void replyTo(const LLSD& request, const LLSD& reply)
{
    sendReply(reply, request);
}

bool voiceReady()
{
    return LLVoiceClient::instanceExists() && LLVoiceClient::getInstance()->voiceEnabled()
        && LLVoiceClient::getInstance()->isVoiceWorking();
}

bool micOpen()
{
    // as LLVoiceClient::updateMicMuteLogic: open unless push-to-talk is in use and not pressed
    return voiceReady() && !gSavedSettings.getBOOL("VoiceDisableMic")
        && (!gSavedSettings.getBOOL("PTTCurrentlyEnabled") || LLVoiceClient::getInstance()->getUserPTTState());
}

bool isP2PInvite(const LLSD& payload)
{
    return payload["notify_box_type"].asString() == "VoiceInviteP2P";
}

LLUUID ringKey(const LLSD& payload)
{
    // accepting a one-to-one call opens the ordinary IM session with the caller
    return isP2PInvite(payload) ? LLIMMgr::computeSessionID(IM_NOTHING_SPECIAL, payload["caller_id"].asUUID())
                                : payload["session_id"].asUUID();
}

LLSD ringingInfo(const LLSD& payload)
{
    const std::string box = payload["notify_box_type"].asString();
    std::string name = payload["session_name"].asString();
    LLGroupData group;
    if (gAgent.getGroupData(payload["session_id"].asUUID(), group))
        name = group.mName;
    return llsd::map(
        "session_id", ringKey(payload),
        "session_type", box == "VoiceInviteP2P" ? "p2p" : box == "VoiceInviteGroup" ? "group" : "conference",
        "session_name", name,
        "from_id", payload["caller_id"].asUUID(),
        "from", payload["caller_name"].asString(),
        "voice", box != "InviteAdHoc",
        "dir", "in");
}

LLSD callInfo(const LLUUID& session_id)
{
    LLSD out = llsd::map("session_id", session_id);
    if (LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id))
    {
        out["session_type"] = sessionTypeName(s);
        out["session_name"] = s->mName;
        out["other_id"] = s->mOtherParticipantID;
    }
    if (LLVoiceChannel* channel = LLVoiceChannel::getChannelByID(session_id))
        out["dir"] = channel->getCallDirection() == LLVoiceChannel::INCOMING_CALL ? "in" : "out";
    return out;
}

// Answer as the window's buttons do (they close it too); without a window, the same thing they call.
void respond(bool accept, const LLSD& payload)
{
    if (auto* dialog = LLFloaterReg::findTypedInstance<LLIncomingCallDialog>("incoming_call", payload))
    {
        if (accept)
            LLIncomingCallDialog::onAccept(dialog);
        else
            LLIncomingCallDialog::onReject(dialog);
    }
    else
    {
        LLIncomingCallDialog::processCallResponse(accept ? 0 : 1, payload);
    }
}

void checkRinging(F64 now)
{
    const F64 ring_time = (F64)gSavedSettings.getS32("IbashoCallRingTime");
    std::vector<LLUUID> missed, gone;
    for (const auto& [id, r] : sRinging)
    {
        if (ring_time > 0.0 && now - r.since > ring_time && isP2PInvite(r.payload))
            missed.push_back(id);
        else if (now - r.since > 2.0 && !LLFloaterReg::findInstance("incoming_call", r.payload))
            gone.push_back(id); // its window went some other way (the session closed under it)
    }
    for (const LLUUID& id : missed)
    {
        auto it = sRinging.find(id);
        if (it == sRinging.end())
            continue;
        it->second.why = "missed";
        const LLSD payload = it->second.payload; // answering erases the entry
        respond(false, payload);
    }
    for (const LLUUID& id : gone)
    {
        auto it = sRinging.find(id);
        if (it == sRinging.end())
            continue;
        LLSD ev = ringingInfo(it->second.payload);
        sRinging.erase(it);
        ev["state"] = "ended";
        ev["reason"] = "closed";
        ibasho::postEvent("call", ev);
    }
}

void checkCalls()
{
    const F64 now = LLTimer::getTotalSeconds().value();
    if (!sRinging.empty() && now - sRingingChecked > 1.0)
    {
        sRingingChecked = now;
        checkRinging(now);
    }

    LLVoiceChannel* channel = LLVoiceChannel::getCurrentVoiceChannel();
    const LLUUID session = channel ? channel->getSessionID() : LLUUID::null; // null: nearby voice
    const std::string state = session.isNull() ? ""
                            : channel->getState() == LLVoiceChannel::STATE_CONNECTED ? "connected" : "calling";
    if (session == sCallSession && state == sCallState)
        return;
    // a conference gets its real id from the server once it starts: the same call under a new id
    const bool renamed = session.notNull() && sCallSession.notNull() && session != sCallSession
                      && channel == sCallChannel && !LLVoiceChannel::getChannelByID(sCallSession);
    if (session != sCallSession && sCallSession.notNull() && !renamed)
    {
        LLSD ended = callInfo(sCallSession);
        LLVoiceChannel* old = LLVoiceChannel::getChannelByID(sCallSession);
        ended["state"] = "ended";
        ended["reason"] = old && old->getState() == LLVoiceChannel::STATE_ERROR ? "failed"
                        : sCallState == "connected" ? "hung up" : "not connected";
        if (sHungUp == sCallSession)
            ended["mine"] = true; // I left it (IbashoIM hangUp)
        sHungUp.setNull();
        ibasho::postEvent("call", ended);
    }
    const bool news = !renamed || state != sCallState;
    sCallSession = session;
    sCallChannel = session.isNull() ? nullptr : channel;
    sCallState = state;
    if (session.notNull() && news)
    {
        LLSD ev = callInfo(session);
        ev["state"] = state;
        ibasho::postEvent("call", ev);
    }
}

void hookCalls()
{
    if (sCallsHooked)
        return;
    sCallsHooked = true;
    ibasho::onIdle(checkCalls);
}

LLSD sessionInfo(const LLIMModel::LLIMSession* s)
{
    LLSD info = llsd::map(
        "session_id", s->mSessionID,
        "name", s->mName,
        "type", sessionTypeName(s),
        "other_id", s->mOtherParticipantID,
        "unread", s->mParticipantUnreadMessageCount,
        "offline", s->mHasOfflineMessage,
        "ready", s->isP2PSessionType() || s->mSessionInitialized,
        "messages", (LLSD::Integer)s->mMsgs.size());
    if (s->mSessionID == sCallSession)
        info["call"] = sCallState; // the voice call I'm in or joining
    return info;
}

class IbashoIMListener : public LLEventAPI
{
public:
    IbashoIMListener()
        : LLEventAPI("IbashoIM",
                     "Instant messages (P2P, group, conference) and voice calls. Incoming and outgoing messages are\n"
                     "posted to the \"IbashoEvents\" pump as {event:\"im\", ...}, calls as {event:\"call\", ...}.")
    {
        add("send",
            "Send [\"message\"] to one of: [\"to\"] avatar id (opens a P2P session if needed),\n"
            "[\"group_id\"] (joins the group chat if needed) or an existing [\"session_id\"].\n"
            "Group/conference messages wait (up to 20 s) for the session to start. Replies {session_id} or {error}.",
            &IbashoIMListener::send,
            llsd::map("message", LLSD()));
        add("sessions",
            "Reply [\"sessions\"]: open IM sessions {session_id, name, type, other_id, unread, offline, ready, messages,\n"
            "and call (calling or connected) for the one whose voice call I'm in}",
            &IbashoIMListener::sessions,
            llsd::map("reply", LLSD()));
        add("history",
            "Reply [\"messages\"]: the last [\"count\"] (default 20) messages of [\"session_id\"], oldest first,\n"
            "each {from, from_id, message, time, timestamp}. Doesn't mark them read.",
            &IbashoIMListener::history,
            llsd::map("session_id", LLSD(), "reply", LLSD()));
        add("markRead",
            "Clear the unread count of [\"session_id\"]",
            &IbashoIMListener::markRead,
            llsd::map("session_id", LLSD()));
        add("leave",
            "Leave/close IM session [\"session_id\"]",
            &IbashoIMListener::leave,
            llsd::map("session_id", LLSD()));
        add("conference",
            "Start an ad-hoc conference with avatar ids [\"ids\"]; optional first [\"message\"].\n"
            "Replies {session_id} once the server has started it.",
            &IbashoIMListener::conference,
            llsd::map("ids", LLSD()));
        add("call",
            "Start or join a voice call: with [\"to\"] an avatar id (one to one), [\"group_id\"] a group of mine,\n"
            "[\"session_id\"] an open group or conference session, or [\"ids\"] avatar ids for a new conference\n"
            "call. Needs voice chat on. Replies {session_id} once the call is asked for (a new conference: once\n"
            "the server has started it), or {error}. How it goes on comes as IbashoEvents {event: \"call\",\n"
            "state: calling | connected | ended (with a reason: hung up, failed, not connected; mine: true after\n"
            "hangUp), session_id, session_type, session_name, other_id, dir}. Being in a call leaves nearby\n"
            "voice until it ends.\n"
            "The microphone stays off unless IbashoCallMic is on.",
            &IbashoIMListener::call);
        add("answer",
            "Accept an incoming call that is ringing, or decline it with [\"accept\"] false. [\"session_id\"] as\n"
            "its {event: \"call\", state: \"ringing\", session_id, session_type (p2p, group, conference),\n"
            "session_name, from_id, from, voice} gave it; not needed while only one is ringing. Replies\n"
            "{session_id, accepted} or {error}. A one-to-one call rings for IbashoCallRingTime seconds (120), then\n"
            "is declined and posts {event: \"call\", state: \"ended\", reason: \"missed\"}; a group's or a\n"
            "conference's stays until it's answered.",
            &IbashoIMListener::answer);
        add("hangUp",
            "Leave the voice call I'm in or joining ([\"session_id\"]: that one). The IM session stays open.\n"
            "Replies {session_id, was_in_call}.",
            &IbashoIMListener::hangUp);
        add("calls",
            "Reply {voice (voice chat is on), mic (the microphone is open), current: {session_id, session_type,\n"
            "session_name, other_id, dir, state} for the call I'm in or joining, ringing: [{session_id,\n"
            "session_type, session_name, from_id, from, voice, secs}]}",
            &IbashoIMListener::calls,
            llsd::map("reply", LLSD()));
    }

private:
    // Send now if the session is ready; group and conference sessions first wait for the
    // server to initialize them (as the IM floater queues messages until then).
    static void sendWhenReady(const LLSD& data, const LLUUID& session_id, const LLUUID& other_id,
                              EInstantMessage dialog, const std::string& text)
    {
        ibasho::deferReply(data, 20.0, [=](LLSD& reply, bool expired)
        {
            LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id);
            // P2P text doesn't wait: P2P sessions only "initialize" for voice.
            bool ready = s && (s->isP2PSessionType() || s->mSessionInitialized);
            if (s && !ready && !expired)
                return false;
            if (!s)
            {
                reply["error"] = "session closed";
                return true;
            }
            if (!ready)
            {
                reply["error"] = "session didn't start (not sent)";
                return true;
            }
            LLSD left = ibasho::messageCount()["left"];
            if (left.isDefined() && left.asInteger() <= 0)
            {
                reply["error"] = "today's message limit is reached (IbashoMaxMessagesPerDay); not sent";
                return true;
            }
            LLIMModel::sendMessage(text, session_id, other_id, dialog); // counted there (ibasho::allowOutgoingMessage)
            reply["session_id"] = session_id;
            return true;
        });
    }

    void send(const LLSD& data)
    {
        std::string err;
        std::string text = data["message"].asString();
        LLUUID session_id;
        LLUUID other_id;
        EInstantMessage dialog = IM_NOTHING_SPECIAL;
        if (!gIMMgr)
            err = "IM manager not ready (not logged in?)";
        else if (text.empty())
            err = "empty message";
        else if (data.has("session_id"))
        {
            session_id = data["session_id"].asUUID();
            LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id);
            if (s)
            {
                other_id = s->mOtherParticipantID;
                dialog = s->mType;
            }
            else
            {
                err = "no such session";
            }
        }
        else if (data.has("group_id"))
        {
            other_id = data["group_id"].asUUID();
            dialog = IM_SESSION_GROUP_START;
            session_id = LLIMMgr::computeSessionID(dialog, other_id);
            if (!gAgent.isInGroup(other_id))
                err = "not a member of that group";
            else if (!gIMMgr->hasSession(session_id))
                LLGroupActions::startIM(other_id);
        }
        else if (data.has("to"))
        {
            other_id = data["to"].asUUID();
            session_id = LLIMMgr::computeSessionID(dialog, other_id);
            if (other_id.isNull() || other_id == gAgentID)
                err = "bad recipient";
            else if (!gIMMgr->hasSession(session_id))
            {
                LLAvatarName av_name;
                std::string name = LLAvatarNameCache::get(other_id, &av_name) ? av_name.getDisplayName()
                                                                               : other_id.asString();
                session_id = gIMMgr->addSession(name, dialog, other_id);
            }
        }
        else
        {
            err = "need to, group_id or session_id";
        }
        if (err.empty() && session_id.isNull())
            err = "could not open session";
        if (!err.empty())
        {
            Response response(LLSD(), data);
            return response.error(err);
        }
        sendWhenReady(data, session_id, other_id, dialog, text);
    }

    void sessions(const LLSD& data)
    {
        Response response(LLSD(), data);
        response["sessions"] = LLSD::emptyArray();
        for (const auto& [id, s] : LLIMModel::getInstance()->mId2SessionMap)
        {
            if (s)
                response["sessions"].append(sessionInfo(s));
        }
    }

    void history(const LLSD& data)
    {
        Response response(LLSD(), data);
        LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(data["session_id"].asUUID());
        if (!s)
            return response.error("no such session");
        response["session"] = sessionInfo(s);
        S32 count = data.has("count") ? data["count"].asInteger() : 20;
        // mMsgs holds the newest first
        std::vector<LLSD> picked;
        for (const LLSD& m : s->mMsgs)
        {
            if ((S32)picked.size() >= count)
                break;
            picked.push_back(llsd::map("from", m["from"], "from_id", m["from_id"], "message", m["message"],
                                       "time", m["time"], "timestamp", m["timestamp"]));
        }
        response["messages"] = LLSD::emptyArray();
        for (auto it = picked.rbegin(); it != picked.rend(); ++it)
            response["messages"].append(*it);
    }

    void markRead(const LLSD& data)
    {
        Response response(LLSD(), data);
        LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(data["session_id"].asUUID());
        if (!s)
            return response.error("no such session");
        s->mNumUnread = 0;
        s->mParticipantUnreadMessageCount = 0;
    }

    void leave(const LLSD& data)
    {
        Response response(LLSD(), data);
        if (!gIMMgr || !gIMMgr->leaveSession(data["session_id"].asUUID()))
            response.error("no such session");
    }

    // The session a call would be in, opened if need be, or why not.
    static std::string callSession(const LLSD& data, LLUUID& session_id)
    {
        if (!gIMMgr)
            return "IM manager not ready (not logged in?)";
        if (!voiceReady())
            return "voice chat is off";
        if (data.has("session_id"))
        {
            session_id = data["session_id"].asUUID();
            if (!sRinging.count(session_id) && !gIMMgr->hasSession(session_id))
                return "no such session";
        }
        else if (data.has("group_id"))
        {
            // as LLGroupActions::startCall
            LLUUID group_id = data["group_id"].asUUID();
            LLGroupData group;
            if (!gAgent.getGroupData(group_id, group))
                return "not a member of that group";
            session_id = LLIMMgr::computeSessionID(IM_SESSION_GROUP_START, group_id);
            if (!sRinging.count(session_id))
                session_id = gIMMgr->addSession(group.mName, IM_SESSION_GROUP_START, group_id);
        }
        else if (data.has("to"))
        {
            // as LLAvatarActions::startCall
            LLUUID other_id = data["to"].asUUID();
            if (other_id.isNull() || other_id == gAgentID)
                return "bad avatar id";
            session_id = LLIMMgr::computeSessionID(IM_NOTHING_SPECIAL, other_id);
            if (!sRinging.count(session_id))
            {
                LLAvatarName av_name;
                std::string name = LLAvatarNameCache::get(other_id, &av_name) ? av_name.getDisplayName()
                                                                               : other_id.asString();
                session_id = gIMMgr->addSession(name, IM_NOTHING_SPECIAL, other_id);
            }
        }
        else
        {
            return "need to, group_id, session_id or ids";
        }
        if (session_id.isNull() || (!sRinging.count(session_id) && !gIMMgr->hasSession(session_id)))
            return "could not open session";
        return "";
    }

    void call(const LLSD& data)
    {
        if (gIMMgr && voiceReady() && data.has("ids"))
            return conferenceCall(data);
        LLUUID session_id;
        std::string err = callSession(data, session_id);
        if (!err.empty())
            return replyTo(data, llsd::map("error", err));
        hookCalls();
        if (auto it = sRinging.find(session_id); it != sRinging.end())
        {
            // they're calling me already: calling back is answering
            const LLSD payload = it->second.payload;
            respond(true, payload);
            return replyTo(data, llsd::map("session_id", session_id));
        }
        gIMMgr->autoStartCallOnStartup(session_id);
        // The call starts once the server has started the session (a moment, usually): say so if it doesn't.
        ibasho::deferReply(data, 20.0, [session_id](LLSD& reply, bool expired)
        {
            LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id);
            if (s && s->mSessionInitialized)
            {
                reply["session_id"] = session_id;
                return true;
            }
            if (s && !expired)
                return false;
            if (s)
                s->mStartCallOnInitialize = false;
            reply["error"] = s ? "the session didn't start, so no call (does this region have voice?)"
                               : "the session closed, so no call";
            return true;
        });
    }

    // as LLAvatarActions::startAdhocCall; the server gives the conference its real id when it starts
    void conferenceCall(const LLSD& data)
    {
        hookCalls();
        uuid_vec_t ids = ibasho::idList(data);
        LLUUID temp_id = ids.empty() ? LLUUID()
                       : gIMMgr->addSession(LLTrans::getString("conference-title"), IM_SESSION_CONFERENCE_START,
                                            ids[0], ids);
        if (temp_id.isNull())
        {
            Response response(LLSD(), data);
            return response.error("could not start conference");
        }
        gIMMgr->autoStartCallOnStartup(temp_id);
        ibasho::deferReply(data, 20.0, [=](LLSD& reply, bool expired)
        {
            for (const auto& [id, s] : LLIMModel::getInstance()->mId2SessionMap)
            {
                if (s && s->isAdHocSessionType() && s->mSessionInitialized && s->mInitialTargetIDs == ids)
                {
                    reply["session_id"] = s->mSessionID;
                    return true;
                }
            }
            if (expired)
                reply["error"] = "conference didn't start";
            return false;
        });
    }

    void answer(const LLSD& data)
    {
        Response response(LLSD(), data);
        if (!gIMMgr)
            return response.error("IM manager not ready (not logged in?)");
        auto it = sRinging.end();
        if (data.has("session_id"))
            it = sRinging.find(data["session_id"].asUUID());
        else if (sRinging.size() == 1)
            it = sRinging.begin();
        else if (!sRinging.empty())
            return response.error("more than one call is ringing: give session_id");
        if (it == sRinging.end())
            return response.error("no call is ringing" + std::string(data.has("session_id") ? " with that session_id" : ""));
        const bool accept = !data.has("accept") || data["accept"].asBoolean();
        hookCalls();
        response["session_id"] = it->first;
        response["accepted"] = accept;
        const LLSD payload = it->second.payload; // answering erases the entry
        respond(accept, payload);
    }

    void hangUp(const LLSD& data)
    {
        Response response(LLSD(), data);
        hookCalls();
        LLVoiceChannel* current = LLVoiceChannel::getCurrentVoiceChannel();
        LLUUID session_id = data.has("session_id") ? data["session_id"].asUUID()
                          : current ? current->getSessionID() : LLUUID::null;
        LLVoiceChannel* channel = session_id.isNull() ? nullptr : LLVoiceChannel::getChannelByID(session_id);
        const bool in_call = channel && channel == current;
        response["session_id"] = session_id;
        response["was_in_call"] = in_call;
        if (in_call && gIMMgr)
        {
            sHungUp = session_id;
            gIMMgr->endCall(session_id);
        }
    }

    void calls(const LLSD& data)
    {
        Response response(LLSD(), data);
        hookCalls();
        checkCalls();
        response["voice"] = voiceReady();
        response["mic"] = micOpen();
        if (sCallSession.notNull())
        {
            response["current"] = callInfo(sCallSession);
            response["current"]["state"] = sCallState;
        }
        response["ringing"] = LLSD::emptyArray();
        const F64 now = LLTimer::getTotalSeconds().value();
        for (const auto& [id, r] : sRinging)
        {
            LLSD entry = ringingInfo(r.payload);
            entry["secs"] = now - r.since;
            response["ringing"].append(entry);
        }
    }

    void conference(const LLSD& data)
    {
        uuid_vec_t ids = ibasho::idList(data);
        LLUUID session_id = ids.empty() || !gIMMgr ? LLUUID()
                          : gIMMgr->addSession("Conference", IM_SESSION_CONFERENCE_START, ids[0], ids);
        if (session_id.isNull())
        {
            Response response(LLSD(), data);
            return response.error("could not start conference");
        }
        // The server gives the conference its real id when it starts; find it by its members.
        std::string text = data["message"].asString();
        ibasho::deferReply(data, 20.0, [=](LLSD& reply, bool expired)
        {
            for (const auto& [id, s] : LLIMModel::getInstance()->mId2SessionMap)
            {
                if (s && s->isAdHocSessionType() && s->mSessionInitialized && s->mInitialTargetIDs == ids)
                {
                    if (!text.empty())
                        LLIMModel::sendMessage(text, s->mSessionID, ids[0], IM_SESSION_CONFERENCE_START);
                    reply["session_id"] = s->mSessionID;
                    return true;
                }
            }
            if (expired)
                reply["error"] = "conference didn't start";
            return false;
        });
    }
};

IbashoIMListener sIbashoIMListener;
} // namespace

namespace ibasho
{
void onIncomingIM(const LLUUID& session_id, const LLUUID& from_id, const std::string& from,
                  const std::string& message, bool offline, EInstantMessage dialog, U32 timestamp)
{
    if (from_id == gAgentID)
        return; // server echo of our own group/conference message; onOutgoingIM reported it
    LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id);
    postEvent("im", llsd::map(
        "dir", "in",
        "session_id", session_id,
        "session_type", sessionTypeName(s),
        "session_name", s ? s->mName : std::string(),
        "from_id", from_id,
        "from", from,
        "message", message,
        "offline", offline,
        "dialog", (S32)dialog,
        "timestamp", (LLSD::Integer)(timestamp ? timestamp : (U32)time_corrected())));
}

void onIncomingCall(const LLSD& payload)
{
    hookCalls();
    sRinging[ringKey(payload)] = Ringing{ payload, LLTimer::getTotalSeconds().value(), std::string() };
    LLSD ev = ringingInfo(payload);
    ev["state"] = "ringing";
    postEvent("call", ev);
}

void onCallResponse(S32 response, const LLSD& payload)
{
    auto it = sRinging.find(ringKey(payload));
    if (it == sRinging.end() || !llsd_equals(it->second.payload["session_id"], payload["session_id"]))
        return; // never rang: declined on arrival (a muted caller, do not disturb), or accepted by calling them
    const std::string why = it->second.why;
    sRinging.erase(it);
    if (response == 0)
        return; // accepted: the call's own events follow (calling, connected, ended)
    LLSD ev = ringingInfo(payload);
    ev["state"] = "ended";
    ev["reason"] = why.empty() ? "declined" : why;
    postEvent("call", ev);
}

bool callMicOn()
{
    return gSavedSettings.getBOOL("IbashoCallMic");
}

void onOutgoingIM(const LLUUID& session_id, const LLUUID& to_id, const std::string& message, EInstantMessage dialog)
{
    LLIMModel::LLIMSession* s = LLIMModel::getInstance()->findIMSession(session_id);
    postEvent("im", llsd::map(
        "dir", "out",
        "session_id", session_id,
        "session_type", s ? sessionTypeName(s) : (dialog == IM_NOTHING_SPECIAL ? "p2p" : "other"),
        "session_name", s ? s->mName : std::string(),
        "to_id", to_id,
        "message", message,
        "dialog", (S32)dialog,
        "timestamp", (LLSD::Integer)time_corrected()));
}

void onObjectIM(const LLUUID& object_id, const LLUUID& owner_id, const std::string& name,
                const std::string& message, const std::string& slurl)
{
    postEvent("object_im", llsd::map(
        "object_id", object_id,
        "owner_id", owner_id,
        "from", name,
        "message", message,
        "slurl", slurl,
        "timestamp", (LLSD::Integer)time_corrected()));
}

void onMoneyBalance(LLMessageSystem* msg)
{
    S32 balance = 0;
    LLUUID tid;
    std::string desc;
    msg->getUUID("MoneyData", "TransactionID", tid);
    msg->getS32("MoneyData", "MoneyBalance", balance);
    msg->getStringFast(_PREHASH_MoneyData, _PREHASH_Description, desc);
    LLSD ev = llsd::map("balance", balance, "transaction_id", tid, "desc", desc);
    if (msg->has("TransactionInfo"))
    {
        S32 type = 0, amount = 0;
        LLUUID source, dest;
        bool source_group = false, dest_group = false;
        std::string item;
        msg->getS32("TransactionInfo", "TransactionType", type);
        msg->getUUID("TransactionInfo", "SourceID", source);
        msg->getBOOL("TransactionInfo", "IsSourceGroup", source_group);
        msg->getUUID("TransactionInfo", "DestID", dest);
        msg->getBOOL("TransactionInfo", "IsDestGroup", dest_group);
        msg->getS32("TransactionInfo", "Amount", amount);
        msg->getString("TransactionInfo", "ItemDescription", item);
        ev["type"] = type;
        ev["amount"] = amount;
        ev["source_id"] = source;
        ev["dest_id"] = dest;
        ev["source_group"] = source_group;
        ev["dest_group"] = dest_group;
        ev["item"] = item;
        ev["dir"] = dest == gAgentID ? "in" : (source == gAgentID ? "out" : "");
    }
    // Balance replies without a transaction carry no news.
    if ((ev.has("amount") && ev["amount"].asInteger() != 0) || (tid.notNull() && !desc.empty()))
        postEvent("money", ev);
}
} // namespace ibasho
