import assert from "node:assert/strict";
import test from "node:test";
import {
    bmlFontSources,
    fontStacksForMode,
    localFontFaceCss,
    localFontFamilies,
    localFontFiles,
    makeReservation,
    normalizeReservations,
    parseCompanionMessage,
    parseEventReference,
    removeReservation,
    resolveFontAssignmentMode,
    upsertReservation,
    finiteNumber,
    html5FontCss,
    markReservationExecuted,
    matchManagedUrl,
    normalizeEventMask,
    parseTtml,
    reservationConflicts,
    reservationStatus,
    sameReservationTarget,
    sanitizeKeyCodes,
    ttmlCueAt,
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

test("local fonts are preferred over the bundled fallback fonts", () => {
    const split = bmlFontSources("split");
    // ローカルTTF → 従来woff2 → システムフォント の順に落ちる
    assert.match(split.squareGothic, /^url\('\.\.\/dist\/local-square\.ttf'\) format\('truetype'\), url\('\.\.\/dist\/Kosugi-Regular\.woff2'\) format\('woff2'\), local\('Kosugi'\)/);
    assert.match(split.roundGothic, /^url\('\.\.\/dist\/local-round\.ttf'\) format\('truetype'\), url\('\.\.\/dist\/KosugiMaru-Regular\.woff2'\) format\('woff2'\), local\('Kosugi Maru'\)/);
    assert.match(split.boldRoundGothic, /^url\('\.\.\/dist\/local-bold-round\.ttf'\) format\('truetype'\), url\('\.\.\/dist\/KosugiMaru-Bold\.woff2'\) format\('woff2'\), local\('Kosugi Maru'\)/);
    assert.notEqual(split.squareGothic, split.roundGothic);
    // sharedでは角も丸ゴシック系を使う
    const shared = bmlFontSources("shared");
    assert.equal(shared.squareGothic, shared.roundGothic);
    assert.equal(localFontFiles.square, "local-square.ttf");
    assert.equal(localFontFiles.round, "local-round.ttf");
    assert.equal(localFontFiles.boldRound, "local-bold-round.ttf");
});

test("local font faces are registered for captions with bold as weight 700", () => {
    const css = localFontFaceCss();
    assert.match(css, new RegExp(`@font-face \\{ font-family: '${localFontFamilies.square}'; font-weight: 400;[^}]*url\\('dist/local-square\\.ttf'\\) format\\('truetype'\\)`));
    assert.match(css, new RegExp(`@font-face \\{ font-family: '${localFontFamilies.round}'; font-weight: 400;[^}]*url\\('dist/local-round\\.ttf'\\) format\\('truetype'\\)`));
    // 太丸は丸ゴシックの700として登録し、合成ボールドが二重にかからない
    assert.match(css, new RegExp(`@font-face \\{ font-family: '${localFontFamilies.round}'; font-weight: 700;[^}]*url\\('dist/local-bold-round\\.ttf'\\) format\\('truetype'\\), url\\('dist/KosugiMaru-Bold\\.woff2'\\)`));
    // 字幕用stackはローカルフォントを先頭に置き、無ければ従来stackへ落ちる
    const split = fontStacksForMode("split");
    assert.ok(split.roundGothic.startsWith(`'${localFontFamilies.round}', 'Kosugi Maru'`));
    assert.ok(split.squareGothic.startsWith(`'${localFontFamilies.square}', Kosugi`));
    const shared = fontStacksForMode("shared");
    assert.equal(shared.squareGothic, shared.roundGothic);
});

test("boundary matching is segment, port and host strict", () => {
    assert.ok(matchManagedUrl("https://example.jp/app/page", "https://example.jp/app") >= 0);
    assert.equal(matchManagedUrl("https://example.jp/application", "https://example.jp/app"), -1);
    assert.equal(matchManagedUrl("https://sub.example.jp/app", "https://example.jp/app"), -1);
    assert.ok(matchManagedUrl("https://sub.example.jp/app", "*.example.jp/app") >= 0);
    assert.equal(matchManagedUrl("https://example.jp:8443/app", "https://example.jp/app"), -1);
    assert.ok(matchManagedUrl("https://example.jp:8443/app", "https://example.jp:8443/app") >= 0);
    assert.equal(matchManagedUrl("http://example.jp/app", "https://example.jp/app"), -1);
});

test("reservation nulls are not wildcards and series survives execution", () => {
    const start = new Date("2027-01-01T12:00:00+09:00");
    const single = makeReservation("record", { ...defaults, event_id: 10 }, defaults, start, 1800);
    const series = makeReservation("record", { ...defaults, series_id: 7 }, defaults, start, 1800);
    assert.ok(single && series);
    assert.equal(sameReservationTarget(single, series), false);
    assert.equal(removeReservation([single], series).length, 1);
    const after = markReservationExecuted([series], series);
    assert.equal(after.length, 1);
    assert.equal(after[0].startTimeUnixMillis, null);
    assert.equal(reservationStatus(after[0], Date.now()), "series-awaiting-next");
    const noStart = makeReservation("record", { ...defaults, event_id: 11 }, defaults);
    assert.equal(reservationStatus(noStart, Date.now()), "unschedulable-no-start");
    // 長さ不明の録画には上限が仮置きされる
    assert.ok(noStart.durationSeconds > 0 && noStart.durationAssumed);
});

test("overlapping record reservations conflict", () => {
    const start = new Date("2027-01-01T12:00:00+09:00");
    const a = makeReservation("record", { ...defaults, event_id: 1 }, defaults, start, 3600);
    const b = makeReservation("record", { ...defaults, service_id: 0x0401, event_id: 2 }, defaults, start, 3600);
    assert.equal(reservationConflicts([a, b]).length, 1);
    const c = makeReservation("record", { ...defaults, service_id: 0x0401, event_id: 3 }, defaults, new Date(start.getTime() + 7200_000), 3600);
    assert.equal(reservationConflicts([a, c]).length, 0);
});

test("normalization rejects empty and out-of-range values", () => {
    assert.equal(finiteNumber(""), null);
    assert.equal(finiteNumber("  "), null);
    assert.equal(finiteNumber("12"), 12);
    assert.equal(parseEventReference({ original_network_id: 0x10000, transport_stream_id: 1, service_id: 2 }, defaults), null);
    assert.equal(normalizeEventMask(0xffff), 0x1f);
    assert.equal(normalizeEventMask(undefined), 0x1f);
    assert.deepEqual(
        sanitizeKeyCodes({ VK_ENTER: 13, "bad-name": 1, VK_X: 0x10000, VK_Y: "z" }, new Set(["VK_ENTER"])),
        {},
    );
    assert.deepEqual(sanitizeKeyCodes({ VK_ENTER: 13 }), { VK_ENTER: 13 });
});

test("ttml cues parse and select by time", () => {
    const cues = parseTtml('<tt><body><div><p begin="00:00:01.000" end="00:00:03.500">あ<br/>い</p><p begin="4s" dur="2s">う&amp;え</p></div></body></tt>');
    assert.equal(cues.length, 2);
    assert.equal(cues[0].text, "あ\nい");
    assert.equal(ttmlCueAt(cues, 2000).text, "あ\nい");
    assert.equal(ttmlCueAt(cues, 5000).text, "う&え");
    assert.equal(ttmlCueAt(cues, 7000), null);
});

test("html5 font css covers square, round, serif and monospace", () => {
    const css = html5FontCss("split", "https://example.invalid/dist/");
    assert.match(css, /local-square\.ttf/);
    assert.match(css, /local-round\.ttf/);
    assert.match(css, /local-bold-round\.ttf/);
    assert.match(css, /data-font="serif"/);
    assert.match(css, /data-font="monospace"/);
});
