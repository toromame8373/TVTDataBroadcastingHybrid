import assert from "node:assert/strict";
import test from "node:test";
import {
    fontStacksForMode,
    makeReservation,
    normalizeReservations,
    parseCompanionMessage,
    parseEventReference,
    removeReservation,
    resolveFontAssignmentMode,
    upsertReservation,
} from "../src/receiver_features.ts";

const defaults = { originalNetworkId: 0x7fe0, transportStreamId: 0x7fe0, serviceId: 0x0400, eventId: null, seriesId: null };

test("event reference object and URI forms agree", () => {
    assert.deepEqual(
        parseEventReference({ original_network_id: 0x7fe0, transport_stream_id: 0x7fe0, service_id: 0x0400, event_id: 0x1234 }, defaults),
        parseEventReference("arib://7fe0.7fe0.0400/1234", defaults),
    );
    assert.deepEqual(
        parseEventReference("arib://-1.-1.-1/-1", defaults),
        { ...defaults, eventId: null },
    );
    assert.equal(parseEventReference("arib://zzzz.1.2", defaults), null);
});

test("reservations can be added, matched and removed", () => {
    const start = new Date("2027-01-01T12:00:00+09:00");
    const reservation = makeReservation("record", { ...defaults, event_id: 10 }, defaults, start, 1800);
    assert.ok(reservation);
    const list = upsertReservation([], reservation);
    assert.equal(list.length, 1);
    assert.equal(normalizeReservations(list).length, 1);
    const query = makeReservation("record", { ...defaults, event_id: 10 }, defaults, start);
    assert.ok(query);
    assert.equal(removeReservation(list, query).length, 0);
});

test("companion messages require a plain type name", () => {
    assert.deepEqual(parseCompanionMessage('{"type":"key","name":"VK_ENTER"}'), { type: "key", name: "VK_ENTER" });
    assert.equal(parseCompanionMessage('{"type":"../x"}'), null);
    assert.equal(parseCompanionMessage("not json"), null);
});

test("font assignment mode defaults to split and shared uses one family", () => {
    assert.equal(resolveFontAssignmentMode(undefined), "split");
    assert.equal(resolveFontAssignmentMode("unknown"), "split");
    assert.equal(resolveFontAssignmentMode(" Shared "), "shared");
    const split = fontStacksForMode("split");
    assert.notEqual(split.roundGothic, split.squareGothic);
    const shared = fontStacksForMode("shared");
    assert.equal(shared.squareGothic, shared.roundGothic);
    assert.equal(shared.serif, shared.roundGothic);
});
