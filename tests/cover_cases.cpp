using namespace esphome::secplus_gdo;
using namespace esphome::cover;
struct Door : GDODoor {
    using GDODoor::control;
    Door(gdo_door_state_t state = GDO_DOOR_STATE_OPEN, float pos = 1.0f) {
        targets = 0;
        opens = stops = toggles = closes = command_error = status_error = status_reads = 0;
        status = {GDO_DOOR_STATE_OPEN, 0};
        set_sync_state(true);
        set_pre_close_warning_duration(5000);
        set_state(state, pos);
    }
};
int failures = 0;
void check(bool ok, const char *label) {
    if (!ok) { std::cerr << "FAIL: " << label << '\n'; ++failures; }
}
int main() {
    CoverCall toggle; toggle.toggle = true;
    CoverCall close; close.target = 0.0f;
    for (auto motion : {GDO_DOOR_STATE_OPENING, GDO_DOOR_STATE_CLOSING}) {
        Door door(motion, 0.5f);
        door.control(toggle);
        check(toggles == 1 && door.timers.empty(), "toggle stops a moving door immediately");
    }
    {
        Door door;
        door.control(close);
        check(closes == 0 && door.timers.at("pre_close").first == 5000,
              "close waits for the configured warning");
        door.control(toggle);
        check(door.timers.empty() && closes == 0 && toggles == 0 &&
              door.current_operation == COVER_OPERATION_IDLE && door.position == 1.0f,
              "toggle cancels the warning and restores Open without sending a command");
    }
    for (bool use_toggle : {false, true}) {
        Door door;
        door.control(use_toggle ? toggle : close);
        door.fire("pre_close");
        check((use_toggle ? toggles : closes) == 1, "close command sent when warning ends");
        check(door.timers.count("close_watchdog") &&
              door.timers.at("close_watchdog").first == 15000,
              "unmeasured close or toggle allows 15 seconds after the warning");
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_IDLE && door.position == 1.0f,
              "refused close restores the actual Open state");
    }
    for (int ms : {0, 5587, 11854, 65000}) {
        Door door;
        status.close_ms = ms;
        door.control(close); door.fire("pre_close");
        check(door.timers.at("close_watchdog").first > 13000 &&
              door.timers.at("close_watchdog").first >= ms + 5000,
              "a missed Closing report allows time for Closed, even with stale timings");
        door.set_state(GDO_DOOR_STATE_CLOSED, 0.0f);
        const int before = status_reads;
        door.fire("close_watchdog");
        check(door.position == COVER_CLOSED && status_reads == before,
              "watchdog leaves a completed close alone");
    }
    {
        Door door;
        status.close_ms = 20000;
        door.control(close); door.fire("pre_close");
        check(door.timers.at("close_watchdog").first == 25000,
              "refused close is checked five seconds after measured travel");
        if (door.timers.at("target_feedback").first <= 13000) door.fire("target_feedback");
        door.control(close);
        check(stops == 0 && closes == 1, "duplicate Close during a missed Closing report must not send Stop");
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_IDLE, "refused close returns to idle");
        door.set_state(GDO_DOOR_STATE_CLOSED, 0.0f);
        check(door.position == COVER_CLOSED, "late Closed replaces the watchdog result");
    }
    {
        Door door;
        status_error = 1;
        status.close_ms = 20000;
        door.control(close); door.fire("pre_close");
        check(door.timers.at("close_watchdog").first == 15000, "missing status uses the minimum delay");
        status_error = 0;
        status.motor = GDO_MOTOR_STATE_ON;
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_CLOSING, "motor activity overrides stale Open");
    }
    for (auto state : {GDO_DOOR_STATE_CLOSING, GDO_DOOR_STATE_UNKNOWN, GDO_DOOR_STATE_MAX}) {
        Door door;
        door.control(close); door.fire("pre_close");
        status = {state, 5000};
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_CLOSING,
              "watchdog ignores confirmed closing and unknown or invalid status");
    }
    {
        Door door;
        door.control(close); door.fire("pre_close");
        status_error = 1;
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_CLOSING, "status error preserves cover state");
    }
    for (int position : {2500, -1}) {
        Door door;
        door.control(close); door.fire("pre_close");
        status = {GDO_DOOR_STATE_STOPPED, position};
        door.fire("close_watchdog");
        check(door.current_operation == COVER_OPERATION_IDLE &&
              door.position == (position == -1 ? 1.0f : 0.75f),
              "stopped status converts gdolib position and preserves unknown position");
    }
    {
        Door door;
        door.control(close); door.fire("pre_close");
        door.set_state(GDO_DOOR_STATE_OPEN, 1.0f);
        door.control(close);
        check(!door.timers.count("close_watchdog"), "new close cancels the old watchdog");
    }
    {
        Door door;
        door.control(close); command_error = 1; door.fire("pre_close");
        check(door.current_operation == COVER_OPERATION_IDLE && door.position == 1.0f &&
              !door.timers.count("close_watchdog"), "failed send restores state without a watchdog");
    }

    CoverCall open; open.target = 1.0f;
    CoverCall stop; stop.stop = true;
    {
        Door door(GDO_DOOR_STATE_CLOSED, 0.0f);
        door.set_sync_state(false);
        const int before = door.publications;
        door.set_state(GDO_DOOR_STATE_UNKNOWN, 1.0f);
        door.control(open);
        door.control(close);
        door.control(toggle);
        check(door.publications == before && door.position == 0.0f,
              "an unknown snapshot or rejected command cannot publish an unconfirmed position");
        door.set_state(GDO_DOOR_STATE_CLOSED, 0.0f);
        door.set_sync_state(true);
        door.fire("pre_close");
        check(!opens && !closes && !toggles, "reconnection never plays back offline commands");
    }
    {
        Door door;
        door.control(close);
        door.control(open);
        door.fire("pre_close");
        check(closes == 0 && door.current_operation == COVER_OPERATION_IDLE,
              "Open cancels a close warning even while the door is still fully open");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.5f);
        door.control(close);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.6f);
        door.control(open);
        door.fire("pre_close");
        check(opens == 1 && closes == 0 && door.position == 0.6f,
              "Open after warning cancellation uses the latest stopped feedback");
    }
    {
        Door door;
        door.control(close);
        door.set_sync_state(false);
        door.set_sync_state(true);
        door.fire("pre_close");
        check(closes == 0 && door.current_operation == COVER_OPERATION_IDLE,
              "sync loss cancels the queued close even if sync recovers before expiry");
    }
    for (auto state : {GDO_DOOR_STATE_OPENING, GDO_DOOR_STATE_CLOSED}) {
        Door door;
        door.control(toggle);
        door.set_state(state, state == GDO_DOOR_STATE_CLOSED ? 0.0f : 0.5f);
        door.fire("pre_close");
        check(toggles == 0 && (state != GDO_DOOR_STATE_CLOSED || door.position == 0.0f),
              "external motion or a closed report cancels the queued toggle");
    }
    {
        Door door(GDO_DOOR_STATE_CLOSING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_toggle_only(true);
        door.control(close);
        door.fire("pre_close");
        check(toggles == 1 && door.timers.count("close_door"),
              "duplicate stopped feedback and warning preserve toggle-only reclose direction");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_toggle_only(true);
        door.control(open);
        command_error = 1;
        door.fire("stop_door");
        command_error = 0;
        door.fire("open_door");
        check(toggles == 1, "failed intermediate Stop cancels the followup toggle");
    }
    for (bool lose_sync : {false, true}) {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_toggle_only(true);
        door.control(open);
        check(toggles == 1 && door.timers.count("open_door"), "toggle-only reopening queues its followup");
        door.set_state(GDO_DOOR_STATE_CLOSING, 0.3f);
        if (lose_sync) {
            door.set_sync_state(false);
            door.set_sync_state(true);
        } else {
            door.control(stop);
        }
        door.fire("stop_door");
        door.fire("open_door");
        check(toggles == 1, "Stop or sync loss cancels delayed toggle-only commands");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_toggle_only(true);
        door.state_callback = [&]() { door.control(open); };
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        check(toggles == 1 && door.timers.count("stop_door") && door.timers.count("open_door"),
              "an idle automation can reopen using the newly reported stopped state");
    }
#ifdef USE_MQTT
    {
        Door door(GDO_DOOR_STATE_UNKNOWN);
        int before = door.publications;
        door.set_state(GDO_DOOR_STATE_CLOSED, 0.0f);
        door.set_state(GDO_DOOR_STATE_OPEN, 1.0f);
        check(door.publications == before + 2, "MQTT publishes terminal state changes while idle");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.2f);
        door.set_state(GDO_DOOR_STATE_OPENING, 0.3f);
        int before = door.publications;
        door.set_state(GDO_DOOR_STATE_OPENING, 0.4f);
        check(door.publications == before + 1, "MQTT publishes changing position during steady motion");
        door.set_state(GDO_DOOR_STATE_OPENING, 0.4f);
        check(door.publications == before + 1, "MQTT still suppresses identical position and operation");
    }
#endif
    {
        Door door;
        bool once = false;
        door.state_callback = [&]() { if (!once) { once = true; door.control(stop); } };
        door.control(close);
        door.fire("pre_close");
        check(closes == 0, "synchronous Stop cancels warning before timer is armed");
    }
    {
        Door door;
        int publications = 0;
        door.state_callback = [&]() { if (++publications == 1) door.control(close); };
        door.control(close);
        door.fire("pre_close");
        check(publications == 1 && closes == 1, "synchronous duplicate Close preserves one warning and one command");
    }
    {
        Door door(GDO_DOOR_STATE_STOPPED, -1.0f);
        door.control(open);
        check(opens == 1, "unknown position does not suppress Open");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_toggle_only(true);
        door.control(open);
        door.set_state(GDO_DOOR_STATE_CLOSING, 0.3f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.3f);
        door.fire("stop_door"); door.fire("open_door");
        check(toggles == 1, "unexpected stopped feedback cancels corrective toggle sequence");
    }
    {
        Door door(GDO_DOOR_STATE_CLOSED, 0.0f);
        GDOComponent parent; door.set_parent(&parent);
        command_error = 1;
        CoverCall half; half.target = 0.5f; door.control(half);
        check(parent.notifications == 0, "rejected command does not mask wireless motion");
    }
    for (auto motion : {GDO_DOOR_STATE_OPENING, GDO_DOOR_STATE_CLOSING}) {
        Door door(motion, 0.4f);
        CoverCall half; half.target = 0.5f; door.control(half);
        check(stops == 1 && targets == 0, "partial retarget stops before submitting new target");
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.45f);
        check(targets == 1, "partial retarget resumes after confirmed Stop");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        CoverCall half; half.target = 0.5f; door.control(half);
        door.control(stop);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.45f);
        check(targets == 0, "user Stop cancels pending retarget");
    }
    {
        Door door(GDO_DOOR_STATE_STOPPED, 1.0f);
        door.control(open);
        check(opens == 1, "only a confirmed Open endpoint suppresses Open");
    }
    {
        Door door;
        door.control(close);
        CoverCall half; half.target = 0.5f;
        door.control(half); door.fire("pre_close");
        check(targets == 1 && closes == 0, "warning retarget replaces its delayed destination");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        door.set_toggle_only(true); door.control(open);
        door.set_state(GDO_DOOR_STATE_CLOSING, 0.3f);
        door.fire("stop_door");
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.3f);
        door.fire("open_door");
        check(toggles == 2, "confirmed planned Stop permits corrective toggle");
    }
    {
        Door door(GDO_DOOR_STATE_CLOSED, 0.0f);
        CoverCall half; half.target = 0.5f; door.control(half);
        door.set_state(GDO_DOOR_STATE_OPENING, 0.3f);
        door.control(open);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f);
        check(opens == 1, "partial move can be retargeted to full Open");
    }
    for (auto protocol : {GDO_PROTOCOL_UNKNOWN, GDO_PROTOCOL_SEC_PLUS_V1, GDO_PROTOCOL_SEC_PLUS_V2}) {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_sync_state(false);
        status.protocol = protocol;
        door.control(stop);
        check(stops == (protocol == GDO_PROTOCOL_SEC_PLUS_V2 ? 1 : 0),
              "stale explicit Stop is allowed only with known V2 protocol");
        door.control(open);
        check(opens == 0, "stale Open remains blocked");
    }
    {
        Door door;
        door.control(close); door.control(close); door.fire("pre_close");
        check(closes == 1, "duplicate Close preserves warning timer");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f); door.set_toggle_only(true);
        door.control(open); door.control(open);
        check(toggles == 1 && door.timers.count("stop_door") && door.timers.count("open_door"),
              "duplicate Open preserves corrective toggle sequence");
    }
    {
        Door door;
        door.control(close); command_error = 1; door.fire("pre_close"); command_error = 0;
        door.control(close); door.fire("pre_close");
        check(closes == 2, "rejected warned Close can be retried");
    }
    {
        Door door(GDO_DOOR_STATE_CLOSED, 0.0f);
        door.control(open); door.fire("target_feedback"); door.control(open);
        check(opens == 2, "unconfirmed start expires duplicate suppression");
    }
    {
        Door door(GDO_DOOR_STATE_CLOSED, 0.0f);
        door.control(open); door.set_state(GDO_DOOR_STATE_CLOSING, 0.4f); door.control(open);
        check(stops == 1, "opposing external motion invalidates old target");
    }
    {
        Door door(GDO_DOOR_STATE_STOPPED, -1.0f);
        check(door.position > 0.0f && door.position < 1.0f, "cold unknown position does not display an endpoint");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        GDOComponent parent; door.set_parent(&parent); door.control(stop);
        check(parent.notifications == 0, "Stop does not claim a subsequent motor start");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f); door.set_toggle_only(true);
        door.control(open); door.set_state(GDO_DOOR_STATE_CLOSING, 0.3f);
        door.fire("stop_door"); door.set_state(GDO_DOOR_STATE_STOPPED, 0.3f);
        door.control(open);
        check(toggles == 1 && door.timers.count("open_door"), "duplicate after planned Stop preserves queued followup");
        door.fire("open_door");
        check(toggles == 2, "duplicate after planned Stop preserves one corrective followup");
    }
    {
        Door door(GDO_DOOR_STATE_OPENING, 0.4f);
        door.set_state(GDO_DOOR_STATE_STOPPED, 0.4f); door.set_toggle_only(true);
        door.control(open); command_error = 1; door.fire("stop_door"); command_error = 0;
        door.control(open);
        check(toggles == 2, "failed corrective Stop does not suppress retry");
    }
    std::cout << failures << " cover behavior failures\n";
    return failures ? 1 : 0;
}
