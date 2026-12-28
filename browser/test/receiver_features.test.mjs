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
