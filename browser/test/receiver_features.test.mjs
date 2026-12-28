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
    genreInfo,
    normalizeSearchText,
    searchPrograms,
    programProgress,
    nowNextPrograms,
    addViewingHistory,
    normalizeViewingHistory,
    signalQuality,
    parseStreamingLinkTemplates,
    buildStreamingLinks,
    buildChannelBanner,
    programBadges,
    extractCastNames,
    recommendPrograms,
    autoRecordCandidates,
    recordingCleanupCandidates,
    sortRecordings,
    buildEpgUserAgent,
    formatMakerId,
    makeTimedReservation,
    followReservationChanges,
    resolveCaptionSettings,
    selectCaptionCues,
    DrcsGlyphCache,
    convertAribGaiji,
    thumbnailCandidateNames,
    parseSdttSection,
    SdttNoticeDeduper,
    resolveAccessibilitySettings,
    accessibilityCss,
    speakText,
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

test("genre names and colors come from the content nibble", () => {
    assert.equal(genreInfo(0).name, "ニュース／報道");
    assert.equal(genreInfo(7).name, "アニメ／特撮");
    assert.equal(genreInfo(99).name, "その他");
    assert.equal(genreInfo(null).name, "その他");
});

test("program search normalizes kana and width, ANDs keywords", () => {
    const base = Date.parse("2027-01-01T12:00:00+09:00");
    const programs = [
        { title: "アニメ劇場", text: "第1話", genreLevel1: 7, startMs: base, durationSeconds: 1800 },
        { title: "ニュース速報", text: "アニメ関連", genreLevel1: 0, startMs: base + 3600000, durationSeconds: 600 },
        { title: "ドラマＡＢＣ", text: "", genreLevel1: 3, startMs: base + 7200000, durationSeconds: 3600 },
    ];
    assert.equal(normalizeSearchText("アニメ ＡＢＣ"), "あにめ abc");
    assert.equal(searchPrograms(programs, "あにめ").length, 2);
    assert.equal(searchPrograms(programs, "アニメ 劇場").length, 1);
    assert.equal(searchPrograms(programs, "abc").length, 1);
    assert.equal(searchPrograms(programs, "", { genreLevel1: 0 }).length, 1);
    assert.equal(searchPrograms(programs, "", { fromMs: base + 3600000 }).length, 2);
});

test("program progress and now/next agree", () => {
    const base = Date.parse("2027-01-01T12:00:00+09:00");
    const programs = [
        { title: "a", startMs: base, durationSeconds: 3600 },
        { title: "b", startMs: base + 3600000, durationSeconds: 3600 },
    ];
    const progress = programProgress(base, 3600, base + 1800000);
    assert.equal(progress.state, "onair");
    assert.equal(progress.ratio, 0.5);
    assert.equal(progress.remainingSeconds, 1800);
    const { current, next } = nowNextPrograms(programs, base + 1800000);
    assert.equal(current.title, "a");
    assert.equal(next.title, "b");
});

test("viewing history dedupes, counts and caps", () => {
    const entry = {
        originalNetworkId: 1, transportStreamId: 2, serviceId: 3,
        serviceName: "s", channelName: "c", lastWatchedMs: 1000,
    };
    let list = addViewingHistory([], entry);
    list = addViewingHistory(list, { ...entry, lastWatchedMs: 2000 });
    assert.equal(list.length, 1);
    assert.equal(list[0].watchCount, 2);
    assert.equal(normalizeViewingHistory(list).length, 1);
    assert.deepEqual(normalizeViewingHistory("x"), []);
    assert.deepEqual(normalizeViewingHistory([{ serviceId: 1 }]), []);
});

test("signal quality classifies level and errors", () => {
    assert.equal(signalQuality({ signalLevelDb: 20 }).level, "good");
    assert.equal(signalQuality({ signalLevelDb: 10 }).level, "fair");
    assert.equal(signalQuality({ signalLevelDb: 3 }).level, "poor");
    assert.equal(signalQuality({ signalLevelDb: 20, errorPackets: 5000 }).level, "fair");
    assert.equal(signalQuality({}).level, "unknown");
});

test("streaming links require https templates with a title slot", () => {
    const templates = parseStreamingLinkTemplates(
        "検索|https://example.invalid/search?q={title};bad|http://example.invalid/{title};no|https://example.invalid/",
    );
    assert.equal(templates.length, 1);
    const links = buildStreamingLinks("番組 名", templates);
    assert.equal(links[0].url, "https://example.invalid/search?q=" + encodeURIComponent("番組 名"));
    assert.deepEqual(buildStreamingLinks("  ", templates), []);
});

test("channel banner model carries genre, time range and progress", () => {
    const base = Date.parse("2027-01-01T12:00:00+09:00");
    const banner = buildChannelBanner({
        serviceName: "svc",
        channelName: "ch",
        program: { title: "t", genreLevel1: 1, startMs: base, durationSeconds: 3600 },
        signal: signalQuality({ signalLevelDb: 20 }),
        nowMs: base + 1800000,
    });
    assert.equal(banner.genreName, "スポーツ");
    assert.equal(banner.progressPercent, 50);
    assert.equal(banner.signalLabel, "良好");
    assert.match(banner.timeRange, /^\d{2}:\d{2}–\d{2}:\d{2}$/);
});

test("program badges cover caption, audio, multi and related", () => {
    const badges = programBadges({
        title: "x", startMs: 0, durationSeconds: 60,
        subtitleAvailable: true, videoCount: 2, eventGroupCount: 1, freeCaMode: 0,
        audio: [
            { componentType: 9, flags: 0x03 },
            { componentType: 3, flags: 0x01 },
        ],
    });
    for (const label of ["字幕", "マルチ音声", "5.1ch", "二ヶ国語", "ステレオ", "マルチ映像", "関連番組", "無料"]) {
        assert.ok(badges.includes(label), label);
    }
});

test("cast names come from extended text headings", () => {
    const names = extractCastNames("あらすじ\n【出演】山田太郎、佐藤花子（司会）\n【スタッフ】演出：鈴木");
    assert.deepEqual(names, ["山田太郎", "佐藤花子"]);
    assert.deepEqual(extractCastNames(undefined), []);
});

test("recommendations use history services and reserved genres", () => {
    const now = 1_000_000;
    const programs = [
        { title: "ドラマA", serviceName: "局1", genreLevel1: 3, startMs: now - 1000, durationSeconds: 3600 },
        { title: "ニュース", serviceName: "局2", genreLevel1: 0, startMs: now - 1000, durationSeconds: 3600 },
        { title: "終わった番組", serviceName: "局1", genreLevel1: 3, startMs: now - 7200_000, durationSeconds: 3600 },
    ];
    const history = [{
        originalNetworkId: 1, transportStreamId: 2, serviceId: 3,
        serviceName: "局1", channelName: "", lastWatchedMs: now, watchCount: 5,
    }];
    const reserved = [{ title: "予約ドラマ", genreLevel1: 3, startMs: now + 86400_000, durationSeconds: 3600 }];
    const result = recommendPrograms({ programs, history, reservedPrograms: reserved, nowMs: now });
    assert.equal(result.length, 1);
    assert.equal(result[0].program.title, "ドラマA");
    assert.ok(result[0].reasons.length >= 2);
});

test("auto record candidates match keywords and genre only in future", () => {
    const now = 1_000_000;
    const programs = [
        { title: "サッカー中継", genreLevel1: 1, startMs: now + 3600_000, durationSeconds: 7200 },
        { title: "サッカー再放送", genreLevel1: 1, startMs: now - 7200_000, durationSeconds: 3600 },
        { title: "料理番組", genreLevel1: 10, startMs: now + 3600_000, durationSeconds: 1800 },
    ];
    assert.deepEqual(
        autoRecordCandidates(programs, [{ keywords: ["さっかー"] }], now).map((p) => p.title),
        ["サッカー中継"],
    );
    assert.deepEqual(
        autoRecordCandidates(programs, [{ keywords: [], genreLevel1: 10 }], now).map((p) => p.title),
        ["料理番組"],
    );
});

test("recording cleanup candidates are oldest first and skip pinned", () => {
    const recordings = [
        { fileName: "new.ts", sizeBytes: 10, modifiedMs: 300 },
        { fileName: "old.ts", sizeBytes: 10, modifiedMs: 100 },
        { fileName: "keep.ts", sizeBytes: 10, modifiedMs: 50, pinned: true },
        { fileName: "mid.ts", sizeBytes: 10, modifiedMs: 200 },
    ];
    assert.deepEqual(recordingCleanupCandidates(recordings, 100, 50), []);
    assert.deepEqual(
        recordingCleanupCandidates(recordings, 35, 50).map((r) => r.fileName),
        ["old.ts", "mid.ts"],
    );
    assert.deepEqual(sortRecordings(recordings).map((r) => r.fileName),
        ["new.ts", "mid.ts", "old.ts", "keep.ts"]);
});

test("pair font mode shares the round file for bold round only", () => {
    assert.equal(resolveFontAssignmentMode("pair"), "pair");
    assert.equal(resolveFontAssignmentMode(" Pair "), "pair");
    assert.equal(resolveFontAssignmentMode("pairs"), "split");
    const pair = bmlFontSources("pair");
    assert.equal(pair.boldRoundGothic, pair.roundGothic);
    assert.notEqual(pair.squareGothic, pair.roundGothic);
    assert.match(pair.squareGothic, /local-square\.ttf/);
    assert.doesNotMatch(pair.boldRoundGothic, /local-bold-round\.ttf/);
    const stacks = fontStacksForMode("pair");
    assert.equal(stacks.boldRoundGothic, stacks.roundGothic);
    assert.notEqual(stacks.squareGothic, stacks.roundGothic);
    const css = html5FontCss("pair", "https://example.invalid/dist/");
    assert.match(css, /local-square\.ttf/);
    assert.match(css, /local-round\.ttf/);
    assert.doesNotMatch(css, /local-bold-round\.ttf/);
    assert.doesNotMatch(css, /KosugiMaru-Bold\.woff2/);
    assert.match(css, /data-font="bold-round"/);
    // splitは従来どおり太丸専用ファイルを参照する
    assert.match(html5FontCss("split", "dist/"), /local-bold-round\.ttf/);
});

test("epg user agent prefers override and zero-pads the maker id", () => {
    assert.equal(
        buildEpgUserAgent({ makerId: 123, modelName: "Model X", browserVersion: "2.3.4" }),
        "Model X EPG/1.0 (4K,4K;000123;Model X;0001;0001;) TVTDataBroadcastingHybrid/2.3.4",
    );
    assert.equal(
        buildEpgUserAgent({ makerId: "42", modelName: "M", browserVersion: "1" }),
        "M EPG/1.0 (4K,4K;000042;M;0001;0001;) TVTDataBroadcastingHybrid/1",
    );
    assert.equal(
        buildEpgUserAgent({ makerId: 1, modelName: "M", override: " Custom UA/1.0 " }),
        "Custom UA/1.0",
    );
    // 空の上書きは無視し、改行はヘッダへ混入させない
    assert.match(buildEpgUserAgent({ override: "  " }), /EPG\/1\.0/);
    assert.doesNotMatch(buildEpgUserAgent({ modelName: "A\r\nB;C" }), /[\r\n;]C/);
    assert.equal(formatMakerId(0), "000000");
    assert.equal(formatMakerId("1234567"), "1234567");
});

test("timed reservations keep timed flag and are scheduled without an event", () => {
    const start = Date.parse("2027-01-01T12:00:00+09:00");
    const timed = makeTimedReservation("record", defaults, start, 1800);
    assert.ok(timed);
    assert.equal(timed.timed, true);
    assert.equal(timed.eventId, null);
    assert.equal(reservationStatus(timed, start - 1000), "scheduled");
    const normalized = normalizeReservations([timed]);
    assert.equal(normalized.length, 1);
    assert.equal(normalized[0].timed, true);
    assert.equal(normalized[0].startTimeUnixMillis, start);
    // 同じ開始時刻の番組予約とは別物として扱う
    const program = makeReservation("record", { ...defaults, event_id: null }, defaults, start, 1800);
    assert.equal(sameReservationTarget(timed, program), false);
    assert.equal(makeTimedReservation("record", defaults, null, 1800), null);
    assert.equal(makeTimedReservation("record", {}, start, 1800), null);
    const tune = makeTimedReservation("tune", "arib://7fe0.7fe0.0400", start);
    assert.equal(tune.durationSeconds, null);
    assert.equal(reservationStatus(tune, start - 1000), "scheduled");
});

test("reservations follow program start and duration changes safely", () => {
    const start = Date.parse("2027-01-01T12:00:00+09:00");
    const reservation = makeReservation("record", { ...defaults, event_id: 10 }, defaults, start, 1800);
    const program = {
        originalNetworkId: defaults.originalNetworkId,
        transportStreamId: defaults.transportStreamId,
        serviceId: defaults.serviceId,
        eventId: 10,
        startMs: start + 600_000,
        durationSeconds: 3600,
    };
    const followed = followReservationChanges([reservation], [program], { nowMs: start - 3600_000 });
    assert.equal(followed.changed, true);
    assert.equal(followed.changes.length, 1);
    assert.equal(followed.reservations[0].startTimeUnixMillis, start + 600_000);
    assert.equal(followed.reservations[0].durationSeconds, 3600);
    // 変更が無ければchangedはfalse
    const same = followReservationChanges(followed.reservations, [program], { nowMs: start - 3600_000 });
    assert.equal(same.changed, false);
    // サービスが違う番組には追随しない
    const otherService = followReservationChanges([reservation],
        [{ ...program, serviceId: defaults.serviceId + 1 }], { nowMs: start - 3600_000 });
    assert.equal(otherService.changed, false);
    // 延長は上限 (既定2時間) で切り詰める
    const extended = followReservationChanges([reservation],
        [{ ...program, durationSeconds: 1800 + 5 * 3600 }], { nowMs: start - 3600_000 });
    assert.equal(extended.reservations[0].durationSeconds, 1800 + 2 * 3600);
    // 大きく前倒しされた番組には追随しない
    const advanced = followReservationChanges([reservation],
        [{ ...program, startMs: start - 2 * 3600_000 }], { nowMs: start - 3 * 3600_000 });
    assert.equal(advanced.changed, false);
    // 開始が大きく過去になった番組には追随しない
    const past = followReservationChanges([reservation],
        [{ ...program, startMs: start - 600_000 }], { nowMs: start - 60_000 });
    assert.equal(past.changed, false);
    // 無効化・時刻指定予約は対象外
    assert.equal(followReservationChanges([reservation], [program], { enabled: false }).changed, false);
    const timed = makeTimedReservation("record", defaults, start, 1800);
    assert.equal(followReservationChanges([timed], [program], { nowMs: start - 3600_000 }).changed, false);
});

test("caption settings normalize language and audio mode", () => {
    assert.deepEqual(resolveCaptionSettings({}), { language: "ja", audioMode: "main" });
    assert.deepEqual(resolveCaptionSettings({ language: "EN", audioMode: "sub" }),
        { language: "en", audioMode: "sub" });
    assert.deepEqual(resolveCaptionSettings({ language: "en-US", audioMode: "main-sub" }),
        { language: "en", audioMode: "main-sub" });
    assert.deepEqual(resolveCaptionSettings({ language: "japanese", audioMode: "both" }),
        { language: "ja", audioMode: "main" });
    assert.deepEqual(resolveCaptionSettings({ captionLanguage: "ko", captionAudioMode: "sub" }),
        { language: "ko", audioMode: "sub" });
});

test("ttml cues carry xml:lang and selection prefers the requested language", () => {
    const xml = '<tt xml:lang="ja"><body><div>'
        + '<p begin="0s" end="2s">日本語</p>'
        + '<p begin="0s" end="2s" xml:lang="en">English</p>'
        + '<p begin="2s" end="4s" xml:lang="en-US">Next</p>'
        + "</div></body></tt>";
    const cues = parseTtml(xml);
    assert.equal(cues.length, 3);
    assert.equal(cues[0].lang, "ja");
    assert.equal(cues[1].lang, "en");
    assert.deepEqual(selectCaptionCues(cues, "en").map((c) => c.text), ["English", "Next"]);
    assert.deepEqual(selectCaptionCues(cues, "ja").map((c) => c.text), ["日本語"]);
    // 一致する言語が無ければ全体を返す
    assert.equal(selectCaptionCues(cues, "ko").length, 3);
    const noLang = parseTtml('<tt><body><p begin="0s">x</p></body></tt>');
    assert.equal(noLang[0].lang, null);
    assert.equal(selectCaptionCues(noLang, "ja").length, 1);
});

test("drcs glyph cache is LRU bounded and round-trips through storage", () => {
    const cache = new DrcsGlyphCache(2);
    cache.set({ code: 0x21, width: 36, height: 36 }, "data:a", 1);
    cache.set({ code: 0x22, width: 36, height: 36 }, "data:b", 2);
    assert.equal(cache.get({ code: 0x21, width: 36, height: 36 }), "data:a");
    cache.set({ code: 0x23, width: 36, height: 36 }, "data:c", 3);
    // 直近参照した0x21は残り、最も古い0x22が落ちる
    assert.equal(cache.size, 2);
    assert.equal(cache.has({ code: 0x22, width: 36, height: 36 }), false);
    assert.equal(cache.get({ code: 0x23, width: 36, height: 36 }), "data:c");
    const restored = DrcsGlyphCache.deserialize(cache.serialize(), 2);
    assert.equal(restored.get({ code: 0x21, width: 36, height: 36 }), "data:a");
    assert.equal(DrcsGlyphCache.deserialize("not json").size, 0);
    const store = new Map();
    const storage = {
        getItem: (k) => store.get(k) ?? null,
        setItem: (k, v) => store.set(k, v),
    };
    assert.equal(cache.saveToStorage(storage), true);
    assert.equal(DrcsGlyphCache.loadFromStorage(storage).size, 2);
    assert.equal(DrcsGlyphCache.loadFromStorage(null).size, 0);
});

test("arib gaiji conversion covers known private-use symbols and weather brackets", () => {
    assert.equal(convertAribGaiji("\uE0FE\uE195"), "[字][終]");
    assert.equal(convertAribGaiji("\uE19B"), "㊙");
    assert.equal(convertAribGaiji("[晴]のち[曇]、[雨]"), "☀のち☁、☂");
    assert.equal(convertAribGaiji("［雪］"), "☃");
    // 対応が分からないものはそのまま残す
    assert.equal(convertAribGaiji("\uE000[字][未知]"), "\uE000[字][未知]");
    assert.equal(convertAribGaiji("通常の文"), "通常の文");
});

test("thumbnail candidate names cover sidecar conventions", () => {
    assert.deepEqual(thumbnailCandidateNames("rec.ts"), [
        "rec.jpg", "rec.png", "rec.webp",
        "rec.thumb.jpg", "rec.thumb.png", "rec.thumb.webp",
        "rec.ts.jpg", "rec.ts.png", "rec.ts.webp",
    ]);
    assert.equal(thumbnailCandidateNames("D:\\rec\\番組.m2ts")[0], "D:\\rec\\番組.jpg");
    assert.equal(thumbnailCandidateNames("/rec/a.b.ts")[0], "/rec/a.b.jpg");
    assert.deepEqual(thumbnailCandidateNames(""), []);
});

function sdttSection(overrides = {}) {
    // ヘッダ15バイト + コンテンツ部1バイト + CRC4バイト
    const body = new Uint8Array(20);
    body[0] = 0xc3;
    const sectionLength = body.length - 3;
    body[1] = 0xb0 | (sectionLength >> 8);
    body[2] = sectionLength & 0xff;
    body[3] = overrides.makerId ?? 0x12;
    body[4] = overrides.modelId ?? 0x34;
    body[5] = 0xc0 | ((overrides.version ?? 3) << 1) | 1;
    body[6] = 0;
    body[7] = 0;
    body[8] = 0x00; body[9] = 0x04;
    body[10] = 0x40; body[11] = 0x31;
    body[12] = 0x03; body[13] = 0xa1; // service_id 929
    body[14] = overrides.contents ?? 1;
    body[15] = 0x00;
    // CRCは検証対象外の組み立てとして0のまま (crcValid=falseになる)
    return body;
}

test("sdtt section parses header fields and rejects other tables", () => {
    const notice = parseSdttSection(sdttSection());
    assert.ok(notice);
    assert.equal(notice.tableId, 0xc3);
    assert.equal(notice.makerId, 0x12);
    assert.equal(notice.modelId, 0x34);
    assert.equal(notice.versionNumber, 3);
    assert.equal(notice.currentNextIndicator, true);
    assert.equal(notice.originalNetworkId, 4);
    assert.equal(notice.transportStreamId, 0x4031);
    assert.equal(notice.serviceId, 929);
    assert.equal(notice.contentsCount, 1);
    assert.equal(notice.updateKind, "receiver");
    assert.equal(parseSdttSection(sdttSection({ makerId: 0xff, modelId: 0xfe })).updateKind, "common");
    const wrong = sdttSection();
    wrong[0] = 0xc2;
    assert.equal(parseSdttSection(wrong), null);
    assert.equal(parseSdttSection(new Uint8Array([0xc3, 0xb0])), null);
    assert.equal(parseSdttSection(null), null);
});

test("sdtt deduper suppresses repeats within the retention window", () => {
    const deduper = new SdttNoticeDeduper(1000);
    const notice = parseSdttSection(sdttSection());
    assert.equal(deduper.shouldNotify(notice, 0), true);
    assert.equal(deduper.shouldNotify(notice, 500), false);
    assert.equal(deduper.shouldNotify(parseSdttSection(sdttSection({ version: 4 })), 500), true);
    // 保持期限を過ぎれば再び通知できる
    assert.equal(deduper.shouldNotify(notice, 1000), true);
});

test("accessibility settings clamp scale and parse booleans", () => {
    assert.deepEqual(resolveAccessibilitySettings({}),
        { captionScale: 100, highContrast: false, audioGuide: false });
    assert.deepEqual(
        resolveAccessibilitySettings({
            accessibilityCaptionScale: 250,
            accessibilityHighContrast: 1,
            audioGuide: "on",
        }),
        { captionScale: 200, highContrast: true, audioGuide: true },
    );
    assert.equal(resolveAccessibilitySettings({ captionScale: 10 }).captionScale, 50);
    assert.equal(resolveAccessibilitySettings({ captionScale: "150" }).captionScale, 150);
    const css = accessibilityCss({ captionScale: 150, highContrast: true, audioGuide: false });
    assert.match(css, /--arib-caption-scale: 1\.5/);
    assert.match(css, /calc\(32px \* 1\.5\)/);
    assert.match(css, /#ffff00/);
    assert.doesNotMatch(
        accessibilityCss({ captionScale: 100, highContrast: false, audioGuide: false }),
        /#ffff00/,
    );
});

test("speakText is a no-op without speech synthesis", () => {
    assert.equal(speakText("案内", { synth: null }), false);
    assert.equal(speakText("", { synth: { speak() { } } }), false);
    const spoken = [];
    const synth = { speak: (u) => spoken.push(u), cancel: () => spoken.push("cancel") };
    const ok = speakText(" 番組案内 ", {
        synth,
        interrupt: true,
        createUtterance: (text) => ({ text }),
    });
    assert.equal(ok, true);
    assert.equal(spoken[0], "cancel");
    assert.equal(spoken[1].text, "番組案内");
    assert.equal(spoken[1].lang, "ja-JP");
    assert.equal(speakText("案内", { enabled: false, synth, createUtterance: (t) => ({ text: t }) }), false);
});

test("recording backend defaults to edcb and dispatch state survives normalization", async () => {
    const { resolveRecordingBackend, edcbDispatchKey, edcbDispatchDecision } =
        await import("../src/receiver_features.ts");
    assert.equal(resolveRecordingBackend(undefined), "edcb");
    assert.equal(resolveRecordingBackend(" EDCB "), "edcb");
    assert.equal(resolveRecordingBackend("internal"), "internal");
    assert.equal(resolveRecordingBackend("bogus"), "edcb");
    const start = Date.parse("2027-01-01T12:00:00+09:00");
    const rec = makeReservation("record", { ...defaults, event_id: 10 }, defaults, start, 1800);
    assert.equal(edcbDispatchDecision(rec, "edcb", start - 1000), "dispatch");
    assert.equal(edcbDispatchDecision(rec, "internal", start - 1000), "internal");
    const tune = makeReservation("tune", { ...defaults, event_id: 10 }, defaults, start, 1800);
    assert.equal(edcbDispatchDecision(tune, "edcb", start - 1000), "not-record");
    const dispatched = { ...rec, edcbStatus: "dispatched", edcbDispatchKey: edcbDispatchKey(rec) };
    assert.equal(edcbDispatchDecision(dispatched, "edcb", start - 1000), "already-dispatched");
    const normalized = normalizeReservations([dispatched]);
    assert.equal(normalized[0].edcbStatus, "dispatched");
    assert.equal(normalized[0].edcbDispatchKey, edcbDispatchKey(rec));
    // 渡した後に開始が動いた単発予約は stale (二重登録しない)
    const moved = { ...dispatched, startTimeUnixMillis: start + 600_000 };
    assert.equal(edcbDispatchDecision(moved, "edcb", start - 1000), "stale");
    // シリーズの次回 (開始が後) は新しい回として渡す
    const series = makeReservation("record", { ...defaults, series_id: 7, event_id: 10 }, defaults, start, 1800);
    const seriesDone = { ...series, edcbStatus: "dispatched", edcbDispatchKey: edcbDispatchKey(series) };
    const next = { ...seriesDone, startTimeUnixMillis: start + 7 * 24 * 3600_000 };
    assert.equal(edcbDispatchDecision(next, "edcb", start - 1000), "dispatch");
    const awaiting = { ...seriesDone, eventId: null, startTimeUnixMillis: null };
    assert.equal(edcbDispatchDecision(awaiting, "edcb", start - 1000), "awaiting-next");
    assert.equal(edcbDispatchDecision(rec, "edcb", start + 1800_000), "expired");
});

test("notice messages normalize, dedupe, prune and track read state", async () => {
    const {
        normalizeNoticeMessage, normalizeNoticeMessages, upsertNoticeMessage,
        markNoticeMessagesRead, unreadNoticeCount, shouldAutoDisplayNotice,
        noticeListLines, resolveNoticeKind,
    } = await import("../src/receiver_features.ts");
    const now = Date.parse("2027-01-15T12:00:00+09:00");
    assert.equal(resolveNoticeKind("csboard"), "cs-board");
    assert.equal(resolveNoticeKind("receiver-message"), "receiver");
    assert.equal(resolveNoticeKind("bogus"), null);
    assert.equal(normalizeNoticeMessage({ kind: "cs-board" }, now), null);
    const notice = normalizeNoticeMessage(
        { kind: "cs-board", title: "お知らせ", body: "本文", receivedAtUnixMillis: now }, now);
    assert.equal(notice.read, false);
    assert.equal(notice.displayMode, "auto");
    assert.equal(shouldAutoDisplayNotice(notice), true);
    assert.equal(shouldAutoDisplayNotice(notice, { autoDisplay: false }), false);
    assert.equal(shouldAutoDisplayNotice({ ...notice, displayMode: "manual" }), false);
    const added = upsertNoticeMessage([], notice, { nowMs: now });
    assert.equal(added.added, true);
    const dup = upsertNoticeMessage(markNoticeMessagesRead(added.list), notice, { nowMs: now });
    assert.equal(dup.added, false);
    assert.equal(unreadNoticeCount(dup.list), 0);
    const old = normalizeNoticeMessage(
        { kind: "receiver", title: "旧", receivedAtUnixMillis: now - 31 * 24 * 3600_000 }, now);
    const pruned = upsertNoticeMessage(dup.list, old, { nowMs: now, retentionDays: 30 });
    assert.equal(pruned.list.some((n) => n.id === old.id), false);
    const mail = normalizeNoticeMessage(
        { kind: "broadcast-mail", body: "メール本文", receivedAtUnixMillis: now }, now);
    assert.equal(mail.title, "放送メール");
    const list = normalizeNoticeMessages([notice, notice, mail, { kind: "x" }], now);
    assert.equal(list.length, 2);
    assert.equal(unreadNoticeCount(list, "cs-board"), 1);
    const lines = noticeListLines(list);
    assert.match(lines[0], /\[未読\] \[(CSボード|放送メール)\]/);
    assert.equal(unreadNoticeCount(markNoticeMessagesRead(list, [notice.id])), 1);
});
