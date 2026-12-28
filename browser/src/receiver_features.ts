// 受信機機能で共通に使う、環境に依存しない小さな部品。

export type EventReference = {
    originalNetworkId: number;
    transportStreamId: number;
    serviceId: number;
    eventId: number | null;
    seriesId: number | null;
};

export type ReservationKind = "tune" | "record";

export type Reservation = EventReference & {
    kind: ReservationKind;
    startTimeUnixMillis: number | null;
    durationSeconds: number | null;
    expireTimeUnixMillis: number | null;
    // シリーズ予約 (実行後も次回放送を探すため残す)
    series?: boolean;
    // 時刻指定予約 (番組に紐付かず、開始時刻と長さだけで実行する)
    timed?: boolean;
    // 長さ不明の録画に上限を仮置きした場合true
    durationAssumed?: boolean;
    // 番組名 (時刻指定予約や外部連携で明示された場合。EDCBへ渡す題名に使う)
    title?: string;
    // 録画予約を外部録画サーバー (EDCB) へ渡した状態。ネイティブ側が
    // reservations.json に記録し、ブラウザ側の正規化でも保持する。
    // pending=未送信/再試行待ち、dispatched=渡し済み、failed=渡せなかった、
    // stale=渡した後に開始・長さが変わった (サーバー側は旧時刻のまま)
    edcbStatus?: "pending" | "dispatched" | "failed" | "stale";
    // 渡し済みの番組を特定するキー (二重登録防止。シリーズの次回判定にも使う)
    edcbDispatchKey?: string;
    edcbError?: string;
    edcbDispatchedAtUnixMillis?: number;
    edcbLastAttemptUnixMillis?: number;
    edcbAttempts?: number;
};

// 長さ不明の録画予約に仮置きする上限 (止まらない録画を防ぐ)
export const DEFAULT_RECORD_DURATION_SECONDS = 3 * 60 * 60;

export function finiteNumber(value: unknown): number | null {
    if (typeof value === "string") {
        const text = value.trim();
        if (text === "") {
            return null;
        }
        const n = Number(text);
        return Number.isFinite(n) ? n : null;
    }
    return typeof value === "number" && Number.isFinite(value) ? value : null;
}

// 未指定 (undefined/null/-1) のときだけfallbackを使う。
// 範囲外・不正な値が明示された場合は静かに置換せずnullを返す。
function idNumber(value: unknown, fallback: number | null): number | null {
    if (value == null || value === -1 || value === "-1") {
        return fallback;
    }
    const n = finiteNumber(value);
    if (n == null || n < 0 || n > 0xffff || !Number.isInteger(n)) {
        return null;
    }
    return n;
}

export function parseEventReference(input: unknown, defaults: Partial<EventReference>): EventReference | null {
    let value: any = input;
    if (typeof input === "string") {
        const text = input.trim();
        // arib://<original_network_id>.<transport_stream_id>.<service_id>[/<event_id>]
        // 各IDは16進表記。-1は現在のサービスを表す。
        const m = /^arib2?:\/\/(-1|[0-9a-f]{1,4})\.(-1|[0-9a-f]{1,4})\.(-1|[0-9a-f]{1,4})(?:\/(-1|[0-9a-f]{1,4}))?\/?$/i.exec(text);
        if (m == null) {
            return null;
        }
        const part = (s: string, fallback: number | null | undefined) => s === "-1" ? fallback ?? null : Number.parseInt(s, 16);
        value = {
            original_network_id: part(m[1], defaults.originalNetworkId),
            transport_stream_id: part(m[2], defaults.transportStreamId),
            service_id: part(m[3], defaults.serviceId),
            event_id: m[4] == null ? null : part(m[4], defaults.eventId),
        };
    }
    if (value == null || typeof value !== "object") {
        return null;
    }
    const originalNetworkId = idNumber(value.original_network_id ?? value.originalNetworkId, defaults.originalNetworkId ?? null);
    const transportStreamId = idNumber(
        value.transport_stream_id ?? value.transportStreamId ?? value.tlv_stream_id ?? value.tlvStreamId,
        defaults.transportStreamId ?? null,
    );
    const serviceId = idNumber(value.service_id ?? value.serviceId, defaults.serviceId ?? null);
    if (originalNetworkId == null || transportStreamId == null || serviceId == null) {
        return null;
    }
    return {
        originalNetworkId,
        transportStreamId,
        serviceId,
        eventId: idNumber(value.event_id ?? value.eventId, defaults.eventId ?? null),
        seriesId: idNumber(value.series_id ?? value.seriesId, defaults.seriesId ?? null),
    };
}

export function parseTimeMillis(value: unknown): number | null {
    if (value instanceof Date) {
        const t = value.getTime();
        return Number.isFinite(t) ? t : null;
    }
    if (typeof value === "number" && Number.isFinite(value)) {
        // 秒で渡されたらしい値はミリ秒へ寄せる
        return value > 0 && value < 100_000_000_000 ? Math.trunc(value * 1000) : Math.trunc(value);
    }
    if (typeof value === "string" && value.trim() !== "") {
        const t = Date.parse(value);
        return Number.isFinite(t) ? t : null;
    }
    return null;
}

// ネイティブ側が記録した題名・EDCB渡し状態を、正規化で落とさないための保持。
// 値の形が正しいものだけを通し、未知の状態文字列は捨てる。
function preservedReservationMeta(input: unknown): Partial<Reservation> {
    if (input == null || typeof input !== "object") {
        return {};
    }
    const value = input as any;
    const meta: Partial<Reservation> = {};
    if (typeof value.title === "string" && value.title !== "" && value.title.length <= 512) {
        meta.title = value.title;
    }
    if (value.edcbStatus === "pending" || value.edcbStatus === "dispatched"
        || value.edcbStatus === "failed" || value.edcbStatus === "stale") {
        meta.edcbStatus = value.edcbStatus;
    }
    if (typeof value.edcbDispatchKey === "string" && value.edcbDispatchKey.length <= 256) {
        meta.edcbDispatchKey = value.edcbDispatchKey;
    }
    if (typeof value.edcbError === "string" && value.edcbError.length <= 512) {
        meta.edcbError = value.edcbError;
    }
    for (const key of ["edcbDispatchedAtUnixMillis", "edcbLastAttemptUnixMillis", "edcbAttempts"] as const) {
        const n = finiteNumber(value[key]);
        if (n != null && n >= 0) {
            meta[key] = Math.trunc(n);
        }
    }
    return meta;
}

export function makeReservation(
    kind: ReservationKind,
    input: unknown,
    defaults: Partial<EventReference>,
    startTime?: unknown,
    durationSeconds?: unknown,
    expireTime?: unknown,
): Reservation | null {
    const ref = parseEventReference(input, defaults);
    if (ref == null) {
        return null;
    }
    const duration = finiteNumber(durationSeconds ?? (input as any)?.duration_seconds ?? (input as any)?.durationSeconds);
    const series = (input as any)?.series === true || ref.seriesId != null;
    const assumed = kind === "record" && !(duration != null && duration > 0);
    return {
        ...ref,
        kind,
        startTimeUnixMillis: parseTimeMillis(startTime ?? (input as any)?.start_time ?? (input as any)?.startTime),
        durationSeconds: duration != null && duration > 0 ? Math.trunc(duration) : assumed ? DEFAULT_RECORD_DURATION_SECONDS : null,
        expireTimeUnixMillis: parseTimeMillis(expireTime ?? (input as any)?.expire_date ?? (input as any)?.expireTime),
        series,
        timed: (input as any)?.timed === true,
        durationAssumed: assumed || (input as any)?.durationAssumed === true,
        ...preservedReservationMeta(input),
    };
}

export function reservationKey(r: Reservation): string {
    return [
        r.kind,
        r.originalNetworkId,
        r.transportStreamId,
        r.serviceId,
        r.eventId ?? "",
        r.seriesId ?? "",
        r.startTimeUnixMillis ?? "",
        r.timed ? "timed" : "",
    ].join(":");
}

// nullをワイルドカードにしない。シリーズ同士だけは開始時刻・イベントが
// 違っても同じシリーズとして扱う (解除で単発予約を消さないため)。
export function sameReservationTarget(a: Reservation, b: Reservation): boolean {
    if (a.kind !== b.kind
        || a.originalNetworkId !== b.originalNetworkId
        || a.transportStreamId !== b.transportStreamId
        || a.serviceId !== b.serviceId) {
        return false;
    }
    if (a.seriesId != null && b.seriesId != null) {
        return a.seriesId === b.seriesId;
    }
    if ((a.seriesId == null) !== (b.seriesId == null)) {
        return false;
    }
    // 時刻指定予約と番組予約は、同じサービス・同じ開始時刻でも別物
    if (!!a.timed !== !!b.timed) {
        return false;
    }
    if (a.eventId !== b.eventId) {
        return false;
    }
    if (a.startTimeUnixMillis == null || b.startTimeUnixMillis == null) {
        return a.startTimeUnixMillis === b.startTimeUnixMillis;
    }
    return Math.abs(a.startTimeUnixMillis - b.startTimeUnixMillis) < 60_000;
}

export type ReservationStatus =
    | "scheduled"
    | "series-awaiting-next"
    | "unschedulable-no-start"
    | "expired";

// 照会結果を正直にするための状態判定。開始時刻が取れない単発予約は
// 「予約済み」ではなく実行不能として区別する。
// 時刻指定予約はeventIdが無くても開始時刻があれば実行可能 (scheduled)。
export function reservationStatus(r: Reservation, nowMillis: number): ReservationStatus {
    if (r.expireTimeUnixMillis != null && r.expireTimeUnixMillis < nowMillis) {
        return "expired";
    }
    if (r.startTimeUnixMillis == null) {
        return r.series || r.seriesId != null ? "series-awaiting-next" : "unschedulable-no-start";
    }
    return "scheduled";
}

// 時間帯が重なる録画予約の競合 (同一サービス含む) を列挙する
export function reservationConflicts(list: Reservation[]): [Reservation, Reservation][] {
    const conflicts: [Reservation, Reservation][] = [];
    const records = list.filter(r => r.kind === "record" && r.startTimeUnixMillis != null);
    for (let i = 0; i < records.length; i++) {
        for (let j = i + 1; j < records.length; j++) {
            const a = records[i];
            const b = records[j];
            if (sameReservationTarget(a, b)) {
                continue;
            }
            const aEnd = a.startTimeUnixMillis! + (a.durationSeconds ?? DEFAULT_RECORD_DURATION_SECONDS) * 1000;
            const bEnd = b.startTimeUnixMillis! + (b.durationSeconds ?? DEFAULT_RECORD_DURATION_SECONDS) * 1000;
            if (a.startTimeUnixMillis! < bEnd && b.startTimeUnixMillis! < aEnd) {
                conflicts.push([a, b]);
            }
        }
    }
    return conflicts;
}

// 実行後の後始末。シリーズ予約は消さず、次回放送を探す状態に戻す。
export function markReservationExecuted(list: Reservation[], executed: Reservation): Reservation[] {
    const result: Reservation[] = [];
    for (const r of list) {
        if (!sameReservationTarget(r, executed)) {
            result.push(r);
        } else if (r.series || r.seriesId != null) {
            // 次回放送待ちに戻す。渡し済みキーだけ残し、同じ回を二重に
            // 渡さない。状態は次回確定時に改めて判定する。
            const { edcbStatus, edcbError, ...rest } = r;
            result.push({ ...rest, eventId: null, startTimeUnixMillis: null });
        }
    }
    return normalizeReservations(result);
}

export function normalizeReservations(value: unknown): Reservation[] {
    if (!Array.isArray(value)) {
        return [];
    }
    const result: Reservation[] = [];
    for (const item of value) {
        if (item == null || typeof item !== "object") {
            continue;
        }
        const kind = (item as any).kind === "record" ? "record" : (item as any).kind === "tune" ? "tune" : null;
        if (kind == null) {
            continue;
        }
        const r = makeReservation(kind, item, {}, (item as any).startTimeUnixMillis, (item as any).durationSeconds, (item as any).expireTimeUnixMillis);
        if (r != null && !result.some(x => reservationKey(x) === reservationKey(r))) {
            result.push(r);
        }
    }
    return result.sort((a, b) => (a.startTimeUnixMillis ?? 0) - (b.startTimeUnixMillis ?? 0));
}

export function upsertReservation(list: Reservation[], reservation: Reservation): Reservation[] {
    return normalizeReservations([
        ...list.filter(x => !sameReservationTarget(x, reservation)),
        reservation,
    ]);
}

export function removeReservation(list: Reservation[], reservation: Reservation): Reservation[] {
    return list.filter(x => !sameReservationTarget(x, reservation));
}

// ---------------------------------------------------------------
// 録画予約の渡し先 (EDCB / 内部録画)。
// 既定はEDCBへ渡し、チューナー管理と録画実行はEDCB側に任せる。
// internalを明示した場合だけ従来どおり開始時刻にTVTest録画を開始する。
// ---------------------------------------------------------------

export type RecordingBackend = "edcb" | "internal";

export function resolveRecordingBackend(value: unknown): RecordingBackend {
    return typeof value === "string" && value.trim().toLowerCase() === "internal"
        ? "internal" : "edcb";
}

// EDCBへ渡す1回分を特定するキー。開始・長さが変われば別キーになり、
// 渡し済みキーと食い違う場合は stale (要再確認) として扱う。
export function edcbDispatchKey(r: Reservation): string | null {
    if (r.kind !== "record" || r.startTimeUnixMillis == null) {
        return null;
    }
    return [
        r.originalNetworkId, r.transportStreamId, r.serviceId,
        r.eventId ?? "", r.timed ? "timed" : "",
        r.startTimeUnixMillis, r.durationSeconds ?? DEFAULT_RECORD_DURATION_SECONDS,
    ].join(":");
}

export type EdcbDispatchDecision =
    | "dispatch"          // 今すぐEDCBへ渡す
    | "already-dispatched" // 同じ回を渡し済み
    | "stale"             // 渡した後に開始・長さが変わった
    | "awaiting-next"     // シリーズの次回が未確定
    | "unschedulable"     // 開始時刻が無く渡せない単発予約
    | "expired"           // 終了済み
    | "internal"          // 内部録画モード
    | "not-record";       // 視聴予約

export function edcbDispatchDecision(
    r: Reservation, backend: RecordingBackend, nowMillis: number,
): EdcbDispatchDecision {
    if (r.kind !== "record") {
        return "not-record";
    }
    if (backend === "internal") {
        return "internal";
    }
    if (r.startTimeUnixMillis == null) {
        return r.series || r.seriesId != null ? "awaiting-next" : "unschedulable";
    }
    const end = r.startTimeUnixMillis
        + (r.durationSeconds ?? DEFAULT_RECORD_DURATION_SECONDS) * 1000;
    if (end <= nowMillis || (r.expireTimeUnixMillis != null && r.expireTimeUnixMillis < nowMillis)) {
        return "expired";
    }
    const key = edcbDispatchKey(r);
    if (key != null && r.edcbDispatchKey === key
        && (r.edcbStatus === "dispatched" || r.edcbStatus === "stale")) {
        return "already-dispatched";
    }
    if (key != null && r.edcbDispatchKey != null && r.edcbDispatchKey !== ""
        && r.edcbDispatchKey !== key && r.edcbStatus === "dispatched") {
        // 同じ予約のまま時刻が動いた。サーバー側の旧予約と二重になるため
        // 自動では渡し直さず、staleとして見える形にする。ただしシリーズで
        // 次回 (別イベント) が確定した場合は新しい回として渡す。
        const parts = r.edcbDispatchKey.split(":");
        const dispatchedEvent = parts[3];
        const currentEvent = String(r.eventId ?? "");
        const dispatchedStart = Number(parts[5]);
        // シリーズの次回はイベントIDが再利用されることがあるため、
        // 開始が前回より後なら新しい回として渡す。
        const isSeriesNext = (r.series || r.seriesId != null)
            && Number.isFinite(dispatchedStart)
            && r.startTimeUnixMillis > dispatchedStart;
        if (dispatchedEvent === currentEvent && !isSeriesNext) {
            return "stale";
        }
    }
    return "dispatch";
}

export type CompanionMessage = {
    type: string;
    [key: string]: unknown;
};

export function parseCompanionMessage(value: unknown): CompanionMessage | null {
    let message: any = value;
    if (typeof value === "string") {
        try {
            message = JSON.parse(value);
        } catch {
            return null;
        }
    }
    if (message == null || typeof message !== "object" || typeof message.type !== "string") {
        return null;
    }
    if (!/^[A-Za-z][A-Za-z0-9_.-]{0,63}$/.test(message.type)) {
        return null;
    }
    return message as CompanionMessage;
}

// フォント割り当てモード
// split: 丸ゴシック系と角ゴシック系を使い分け、太丸は専用ファイルを使う (既定)
// shared: 丸ゴシック系の1書体を共通で使う (太字のウェイトは保持する)
// pair: 角は別ファイル、丸と太丸は丸ファイル共用 (太丸は丸の太字として合成する)
export type FontAssignmentMode = "split" | "shared" | "pair";

export function resolveFontAssignmentMode(value: unknown): FontAssignmentMode {
    if (typeof value !== "string") {
        return "split";
    }
    const mode = value.trim().toLowerCase();
    return mode === "shared" || mode === "pair" ? mode : "split";
}

// ローカルフォント: resources/dist/ に決まった名前で置いたTTFを優先して使う。
// 置いていない/読めない場合は従来のwoff2、次にシステムフォントへ落ちる。
export const localFontFiles = {
    square: "local-square.ttf",
    round: "local-round.ttf",
    boldRound: "local-bold-round.ttf",
} as const;

// 太丸は丸ゴシックの太字ウェイトとして登録し、合成ボールドが二重にかからないようにする
export const localFontFamilies = {
    square: "Local Square Gothic",
    round: "Local Round Gothic",
} as const;

const fallbackFontFiles = {
    square: "Kosugi-Regular.woff2",
    round: "KosugiMaru-Regular.woff2",
    boldRound: "KosugiMaru-Bold.woff2",
} as const;

const roundLocalNames = ["Kosugi Maru", "Yu Gothic UI", "Meiryo UI", "MS Gothic"];
const squareLocalNames = ["Kosugi", "Yu Gothic UI", "Meiryo UI", "MS Gothic"];

function fontFaceSource(localFile: string, fallbackFile: string, localNames: string[], basePath: string): string {
    const locals = localNames.map(name => `local('${name}')`).join(", ");
    return `url('${basePath}${localFile}') format('truetype'), url('${basePath}${fallbackFile}') format('woff2'), ${locals}`;
}

// BMLブラウザへ渡すフォントsource。BML文書側の基準パスは既定で ../dist/
export function bmlFontSources(mode: FontAssignmentMode, basePath = "../dist/") {
    const roundGothic = fontFaceSource(localFontFiles.round, fallbackFontFiles.round, roundLocalNames, basePath);
    // pairでは太丸も丸ファイル共用。同じsource文字列をそのまま渡す。
    const boldRoundGothic = mode === "pair"
        ? roundGothic
        : fontFaceSource(localFontFiles.boldRound, fallbackFontFiles.boldRound, roundLocalNames, basePath);
    const squareGothic = mode === "shared"
        ? roundGothic
        : fontFaceSource(localFontFiles.square, fallbackFontFiles.square, squareLocalNames, basePath);
    return { roundGothic, boldRoundGothic, squareGothic } as const;
}

// 字幕等、メインドキュメント側で使う@font-face定義。基準パスは既定で dist/
// pairでは太丸 (丸の700) も丸ファイル共用にし、太丸専用ファイルは参照しない。
export function localFontFaceCss(basePath = "dist/", mode: FontAssignmentMode = "split"): string {
    const face = (family: string, weight: number, localFile: string, fallbackFile: string, localNames: string[]) =>
        `@font-face { font-family: '${family}'; font-weight: ${weight}; font-style: normal; font-display: swap; src: ${fontFaceSource(localFile, fallbackFile, localNames, basePath)}; }`;
    const boldRoundFace = mode === "pair"
        ? face(localFontFamilies.round, 700, localFontFiles.round, fallbackFontFiles.round, roundLocalNames)
        : face(localFontFamilies.round, 700, localFontFiles.boldRound, fallbackFontFiles.boldRound, roundLocalNames);
    return [
        face(localFontFamilies.square, 400, localFontFiles.square, fallbackFontFiles.square, squareLocalNames),
        face(localFontFamilies.round, 400, localFontFiles.round, fallbackFontFiles.round, roundLocalNames),
        boldRoundFace,
    ].join("\n");
}

const roundGothicStack = `'${localFontFamilies.round}', 'Kosugi Maru', 'Yu Gothic UI', 'Meiryo UI', Meiryo, sans-serif`;
const squareGothicStack = `'${localFontFamilies.square}', Kosugi, 'Yu Gothic UI', 'Meiryo UI', Meiryo, sans-serif`;

export const fontStacks = {
    roundGothic: roundGothicStack,
    boldRoundGothic: roundGothicStack,
    squareGothic: squareGothicStack,
    serif: roundGothicStack,
    monospace: `'${localFontFamilies.square}', Kosugi, 'Yu Gothic UI', 'Meiryo UI', Meiryo, monospace`,
} as const;

export function fontStacksForMode(mode: FontAssignmentMode) {
    if (mode === "pair") {
        // 角は別、丸と太丸は同じ丸stack (太さはfont-weightで分ける)
        return {
            roundGothic: roundGothicStack,
            boldRoundGothic: roundGothicStack,
            squareGothic: squareGothicStack,
            serif: roundGothicStack,
            monospace: fontStacks.monospace,
        } as const;
    }
    if (mode === "shared") {
        return {
            roundGothic: roundGothicStack,
            boldRoundGothic: roundGothicStack,
            squareGothic: roundGothicStack,
            serif: roundGothicStack,
            monospace: `'${localFontFamilies.round}', 'Kosugi Maru', 'Yu Gothic UI', 'Meiryo UI', Meiryo, monospace`,
        } as const;
    }
    return fontStacks;
}

// ---------------------------------------------------------------
// 境界 (managed URL) マッチング
// パスはセグメント境界で照合し (/app は /application に一致しない)、
// ポートは明示があれば一致必須・無ければ既定ポートのみ、
// サブドメインは "*.example.jp" の明示表記でのみ許可する。
// 一致したら優先度スコア (大きいほど具体的)、しなければ -1。
// ---------------------------------------------------------------
export function matchManagedUrl(urlText: string, managed: string): number {
    let url: URL;
    try {
        url = new URL(urlText);
    } catch {
        return -1;
    }
    const text = managed.trim();
    if (text === "") {
        return -1;
    }
    const hasScheme = /^https?:\/\//i.test(text);
    const wildcard = !hasScheme && text.startsWith("*.");
    let m: URL;
    try {
        m = new URL(hasScheme ? text : "http://" + (wildcard ? text.slice(2) : text));
    } catch {
        return -1;
    }
    if (hasScheme && m.protocol !== url.protocol) {
        return -1;
    }
    if (wildcard) {
        if (!url.hostname.endsWith("." + m.hostname)) {
            return -1;
        }
    } else if (url.hostname !== m.hostname) {
        return -1;
    }
    // ポート: 明示があれば一致必須、無ければ既定ポート (空) のみ
    if (m.port !== "") {
        if (url.port !== m.port) {
            return -1;
        }
    } else if (url.port !== "") {
        return -1;
    }
    const hasPath = m.pathname !== "/" || /^https?:\/\/[^/]+\//i.test(text) || /^[^/]+\//.test(text.replace(/^\*\./, ""));
    if (hasPath) {
        const base = m.pathname.endsWith("/") ? m.pathname.slice(0, -1) : m.pathname;
        if (url.pathname !== base && !url.pathname.startsWith(base + "/")) {
            return -1;
        }
        return 1000 + m.pathname.length;
    }
    return m.hostname.length;
}

// ---------------------------------------------------------------
// イベントマスク正規化 (1=即時, 2=NPT, 4=ESイベント, 8=DSM-CCイベント,
// 16=AIT更新)。範囲外ビットは丸める。
// ---------------------------------------------------------------
export const EVENT_MASK_BITS = 0x1f;
export function normalizeEventMask(value: unknown): number {
    const n = finiteNumber(value);
    if (n == null) {
        return EVENT_MASK_BITS;
    }
    return Math.trunc(n) & EVENT_MASK_BITS;
}

// ---------------------------------------------------------------
// キーコード上書きの検証。予約済みプロパティ名や不正値で
// ランタイム初期化が落ちないよう、使えるものだけ残す。
// ---------------------------------------------------------------
export function sanitizeKeyCodes(
    input: unknown,
    reservedNames: ReadonlySet<string> = new Set(),
): { [name: string]: number } {
    const result: { [name: string]: number } = {};
    if (input == null || typeof input !== "object") {
        return result;
    }
    for (const [name, value] of Object.entries(input as Record<string, unknown>)) {
        if (!/^VK_[A-Z0-9_]+$/.test(name) || reservedNames.has(name)) {
            continue;
        }
        const n = finiteNumber(value);
        if (n == null || !Number.isInteger(n) || n < 0 || n > 0xffff) {
            continue;
        }
        result[name] = n;
    }
    return result;
}

// ---------------------------------------------------------------
// ARIB-TTML 字幕の最小パーサ (p/span、begin/end/dur、テキスト)。
// ルビ・外字・レイアウト等の高度な指定は扱わない。
// ---------------------------------------------------------------
export type TtmlCue = { beginMs: number, endMs: number | null, text: string, lang: string | null };

function parseTtmlTime(value: string | undefined): number | null {
    if (value == null) {
        return null;
    }
    const text = value.trim();
    const clock = /^(?:(\d+):)?(\d{1,2}):(\d{1,2})(?:\.(\d{1,3}))?$/.exec(text);
    if (clock) {
        return ((Number(clock[1] ?? 0) * 60 + Number(clock[2])) * 60 + Number(clock[3])) * 1000
            + Number((clock[4] ?? "0").padEnd(3, "0"));
    }
    const offset = /^(\d+(?:\.\d+)?)(ms|s|m|h)$/.exec(text);
    if (offset) {
        const factor = { ms: 1, s: 1000, m: 60_000, h: 3_600_000 }[offset[2] as "ms" | "s" | "m" | "h"];
        return Math.round(Number(offset[1]) * factor);
    }
    return null;
}

function decodeXmlEntities(text: string): string {
    return text
        .replace(/&#x([0-9a-f]+);/gi, (_, hex) => String.fromCodePoint(Number.parseInt(hex, 16)))
        .replace(/&#(\d+);/g, (_, dec) => String.fromCodePoint(Number(dec)))
        .replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&quot;/g, '"')
        .replace(/&apos;/g, "'").replace(/&amp;/g, "&");
}

function xmlLangOf(attrs: string): string | null {
    const value = /\bxml:lang\s*=\s*"([^"]*)"/i.exec(attrs)?.[1]
        ?? /\bxml:lang\s*=\s*'([^']*)'/i.exec(attrs)?.[1]
        ?? /\blang\s*=\s*"([^"]*)"/i.exec(attrs)?.[1];
    const lang = value?.trim().toLowerCase();
    return lang ? lang : null;
}

export function parseTtml(xml: string): TtmlCue[] {
    const cues: TtmlCue[] = [];
    // 文書全体 (tt/body/div) のxml:langを既定とし、p側の指定で上書きする
    const documentLang = xmlLangOf(/<tt\b([^>]*)>/i.exec(xml)?.[1] ?? "")
        ?? xmlLangOf(/<body\b([^>]*)>/i.exec(xml)?.[1] ?? "")
        ?? xmlLangOf(/<div\b([^>]*)>/i.exec(xml)?.[1] ?? "");
    const pPattern = /<p\b([^>]*)>([\s\S]*?)<\/p\s*>/gi;
    let match: RegExpExecArray | null;
    while ((match = pPattern.exec(xml)) != null) {
        const attrs = match[1];
        const attr = (name: string) => new RegExp(`\\b${name}\\s*=\\s*"([^"]*)"`).exec(attrs)?.[1]
            ?? new RegExp(`\\b${name}\\s*=\\s*'([^']*)'`).exec(attrs)?.[1];
        const beginMs = parseTtmlTime(attr("begin")) ?? 0;
        let endMs = parseTtmlTime(attr("end"));
        const durMs = parseTtmlTime(attr("dur"));
        if (endMs == null && durMs != null) {
            endMs = beginMs + durMs;
        }
        const text = decodeXmlEntities(
            match[2].replace(/<br\b[^>]*\/?>/gi, "\n").replace(/<[^>]+>/g, ""),
        ).replace(/[ \t]+\n/g, "\n").trim();
        if (text !== "") {
            cues.push({ beginMs, endMs, text, lang: xmlLangOf(attrs) ?? documentLang });
        }
    }
    return cues.sort((a, b) => a.beginMs - b.beginMs);
}

export function ttmlCueAt(cues: TtmlCue[], timeMs: number): TtmlCue | null {
    let current: TtmlCue | null = null;
    for (const cue of cues) {
        if (cue.beginMs <= timeMs && (cue.endMs == null || timeMs < cue.endMs)) {
            current = cue;
        }
    }
    return current;
}

// ---------------------------------------------------------------
// HTML5アプリ文書へ注入するフォントCSS。角/丸/太丸と
// serif→丸、monospace→角 の寄せを含める。
// ---------------------------------------------------------------
export function html5FontCss(mode: FontAssignmentMode, basePath: string): string {
    const stacks = fontStacksForMode(mode);
    return [
        localFontFaceCss(basePath, mode),
        `:root { --arib-font-round: ${stacks.roundGothic}; --arib-font-square: ${stacks.squareGothic}; --arib-font-bold-round: ${stacks.boldRoundGothic}; }`,
        `body { font-family: ${stacks.squareGothic}; }`,
        `.arib-round, [data-font="round"] { font-family: ${stacks.roundGothic}; }`,
        `.arib-bold-round, [data-font="bold-round"] { font-family: ${stacks.boldRoundGothic}; font-weight: 700; }`,
        `.arib-square, [data-font="square"] { font-family: ${stacks.squareGothic}; }`,
        `.arib-serif, [data-font="serif"] { font-family: ${stacks.serif}; }`,
        `.arib-monospace, [data-font="monospace"] { font-family: ${stacks.monospace}; }`,
    ].join("\n");
}

// ---------------------------------------------------------------
// 番組表まわり: ジャンル、検索、現在/次番組、進捗。
// 放送SI由来の情報だけを使い、外部メタデータには依存しない。
// ---------------------------------------------------------------
export type ProgramSummary = {
    title: string,
    text?: string,
    serviceName?: string,
    genreLevel1?: number | null,
    startMs: number,
    durationSeconds: number,
    eventId?: number | null,
};

const genreTable: { name: string, color: string }[] = [
    { name: "ニュース／報道", color: "#4a7ebb" },
    { name: "スポーツ", color: "#3d9970" },
    { name: "情報／ワイドショー", color: "#e0a458" },
    { name: "ドラマ", color: "#b565a7" },
    { name: "音楽", color: "#7d6fb8" },
    { name: "バラエティ", color: "#d97742" },
    { name: "映画", color: "#8c6d4f" },
    { name: "アニメ／特撮", color: "#4fa3a5" },
    { name: "ドキュメンタリー／教養", color: "#6b8e5a" },
    { name: "劇場／公演", color: "#a5526e" },
    { name: "趣味／教育", color: "#5a7d9a" },
    { name: "福祉", color: "#7a9e7e" },
    { name: "予備", color: "#888888" },
    { name: "予備", color: "#888888" },
    { name: "拡張", color: "#888888" },
    { name: "その他", color: "#666666" },
];

export function genreInfo(level1: unknown): { name: string, color: string } {
    const n = finiteNumber(level1);
    if (n == null || n < 0 || n > 0x0f) {
        return { name: "その他", color: "#666666" };
    }
    return genreTable[Math.floor(n)];
}

// 検索用の正規化: 全角半角・大小・カタカナ/ひらがなの揺れを吸収する。
export function normalizeSearchText(value: unknown): string {
    if (typeof value !== "string") {
        return "";
    }
    return value.normalize("NFKC").toLowerCase()
        .replace(/[ァ-ヶ]/g, (c) => String.fromCharCode(c.charCodeAt(0) - 0x60))
        .replace(/[\s　]+/g, " ")
        .trim();
}

export type ProgramSearchOptions = {
    genreLevel1?: number | null,
    fromMs?: number | null,
    limit?: number,
};

// キーワードは空白区切りのAND。タイトル・概要・サービス名・ジャンル名を対象にする。
export function searchPrograms(
    programs: ProgramSummary[],
    query: string,
    options: ProgramSearchOptions = {},
): ProgramSummary[] {
    const keywords = normalizeSearchText(query).split(" ").filter((k) => k.length > 0);
    const limit = Math.max(1, Math.min(200, Math.floor(options.limit ?? 50)));
    const results = programs.filter((p) => {
        if (options.genreLevel1 != null && p.genreLevel1 !== options.genreLevel1) {
            return false;
        }
        if (options.fromMs != null && p.startMs + p.durationSeconds * 1000 <= options.fromMs) {
            return false;
        }
        if (keywords.length === 0) {
            return true;
        }
        const haystack = normalizeSearchText(
            `${p.title} ${p.text ?? ""} ${p.serviceName ?? ""} ${genreInfo(p.genreLevel1).name}`,
        );
        return keywords.every((k) => haystack.includes(k));
    });
    results.sort((a, b) => a.startMs - b.startMs);
    return results.slice(0, limit);
}

export type ProgramProgress = {
    state: "before" | "onair" | "after" | "unknown",
    ratio: number,
    remainingSeconds: number | null,
};

export function programProgress(
    startMs: number,
    durationSeconds: number,
    nowMs: number,
): ProgramProgress {
    if (!Number.isFinite(startMs) || !Number.isFinite(durationSeconds) || durationSeconds <= 0) {
        return { state: "unknown", ratio: 0, remainingSeconds: null };
    }
    const endMs = startMs + durationSeconds * 1000;
    if (nowMs < startMs) {
        return { state: "before", ratio: 0, remainingSeconds: Math.ceil((startMs - nowMs) / 1000) };
    }
    if (nowMs >= endMs) {
        return { state: "after", ratio: 1, remainingSeconds: 0 };
    }
    return {
        state: "onair",
        ratio: (nowMs - startMs) / (durationSeconds * 1000),
        remainingSeconds: Math.ceil((endMs - nowMs) / 1000),
    };
}

export function nowNextPrograms(
    programs: ProgramSummary[],
    nowMs: number,
): { current: ProgramSummary | null, next: ProgramSummary | null } {
    const sorted = [...programs].sort((a, b) => a.startMs - b.startMs);
    let current: ProgramSummary | null = null;
    let next: ProgramSummary | null = null;
    for (const p of sorted) {
        if (p.startMs <= nowMs && nowMs < p.startMs + p.durationSeconds * 1000) {
            current = p;
        } else if (p.startMs > nowMs && next == null) {
            next = p;
        }
    }
    return { current, next };
}

// ---------------------------------------------------------------
// 視聴履歴（最近見たチャンネル）
// ---------------------------------------------------------------
export type ViewingHistoryEntry = {
    originalNetworkId: number,
    transportStreamId: number,
    serviceId: number,
    serviceName: string,
    channelName: string,
    lastWatchedMs: number,
    watchCount: number,
};

export const VIEWING_HISTORY_LIMIT = 50;

function historyKey(e: ViewingHistoryEntry): string {
    return `${e.originalNetworkId}.${e.transportStreamId}.${e.serviceId}`;
}

export function normalizeViewingHistory(value: unknown): ViewingHistoryEntry[] {
    if (!Array.isArray(value)) {
        return [];
    }
    const entries: ViewingHistoryEntry[] = [];
    for (const item of value) {
        if (item == null || typeof item !== "object") {
            continue;
        }
        const o = item as Record<string, unknown>;
        const onid = finiteNumber(o.originalNetworkId);
        const tsid = finiteNumber(o.transportStreamId);
        const sid = finiteNumber(o.serviceId);
        const last = finiteNumber(o.lastWatchedMs);
        if (onid == null || tsid == null || sid == null || last == null) {
            continue;
        }
        entries.push({
            originalNetworkId: Math.floor(onid),
            transportStreamId: Math.floor(tsid),
            serviceId: Math.floor(sid),
            serviceName: typeof o.serviceName === "string" ? o.serviceName.slice(0, 64) : "",
            channelName: typeof o.channelName === "string" ? o.channelName.slice(0, 64) : "",
            lastWatchedMs: last,
            watchCount: Math.max(1, Math.floor(finiteNumber(o.watchCount) ?? 1)),
        });
    }
    entries.sort((a, b) => b.lastWatchedMs - a.lastWatchedMs);
    return entries.slice(0, VIEWING_HISTORY_LIMIT);
}

export function addViewingHistory(
    list: ViewingHistoryEntry[],
    entry: Omit<ViewingHistoryEntry, "watchCount">,
    limit: number = VIEWING_HISTORY_LIMIT,
): ViewingHistoryEntry[] {
    const cap = Math.max(1, Math.min(VIEWING_HISTORY_LIMIT, Math.floor(limit)));
    const key = historyKey({ ...entry, watchCount: 1 });
    const existing = list.find((e) => historyKey(e) === key);
    const rest = list.filter((e) => historyKey(e) !== key);
    const merged: ViewingHistoryEntry = {
        ...entry,
        watchCount: (existing?.watchCount ?? 0) + 1,
    };
    return [merged, ...rest]
        .sort((a, b) => b.lastWatchedMs - a.lastWatchedMs)
        .slice(0, cap);
}

// ---------------------------------------------------------------
// 信号状態の分類
// ---------------------------------------------------------------
export type SignalQuality = {
    level: "good" | "fair" | "poor" | "unknown",
    label: string,
};

export function signalQuality(input: {
    signalLevelDb?: number | null,
    errorPackets?: number | null,
    dropPackets?: number | null,
}): SignalQuality {
    const db = finiteNumber(input.signalLevelDb);
    const errors = (finiteNumber(input.errorPackets) ?? 0) + (finiteNumber(input.dropPackets) ?? 0);
    if (db == null && errors === 0) {
        return { level: "unknown", label: "不明" };
    }
    // 信号レベルはチューナー依存のため目安。エラーが多ければ一段落とす。
    let score = db == null ? 1 : db >= 15 ? 2 : db >= 8 ? 1 : 0;
    if (errors > 1000) {
        score = Math.max(0, score - 1);
    }
    if (score >= 2) {
        return { level: "good", label: "良好" };
    }
    if (score === 1) {
        return { level: "fair", label: "普通" };
    }
    return { level: "poor", label: "弱い" };
}

// ---------------------------------------------------------------
// 配信リンク: 設定テンプレートから検索URLを組み立てて開くだけ。
// 形式は "ラベル|https://example.invalid/search?q={title};..." 。
// https 以外と {title} の無いテンプレートは受け付けない。
// ---------------------------------------------------------------
export type StreamingLinkTemplate = { label: string, urlTemplate: string };
export type StreamingLink = { label: string, url: string };

export function parseStreamingLinkTemplates(value: unknown): StreamingLinkTemplate[] {
    if (typeof value !== "string") {
        return [];
    }
    const templates: StreamingLinkTemplate[] = [];
    for (const part of value.split(";")) {
        const sep = part.indexOf("|");
        if (sep <= 0) {
            continue;
        }
        const label = part.slice(0, sep).trim().slice(0, 32);
        const urlTemplate = part.slice(sep + 1).trim();
        if (label.length === 0 || !urlTemplate.startsWith("https://") || !urlTemplate.includes("{title}")) {
            continue;
        }
        try {
            new URL(urlTemplate.replace("{title}", "x"));
        } catch {
            continue;
        }
        templates.push({ label, urlTemplate });
        if (templates.length >= 8) {
            break;
        }
    }
    return templates;
}

export function buildStreamingLinks(title: string, templates: StreamingLinkTemplate[]): StreamingLink[] {
    const trimmed = title.trim();
    if (trimmed.length === 0) {
        return [];
    }
    return templates.map((t) => ({
        label: t.label,
        url: t.urlTemplate.replaceAll("{title}", encodeURIComponent(trimmed)),
    }));
}

// ---------------------------------------------------------------
// チャンネルバナーの表示モデル
// ---------------------------------------------------------------
export type ChannelBanner = {
    serviceName: string,
    channelName: string,
    title: string,
    genreName: string,
    genreColor: string,
    timeRange: string,
    progressPercent: number,
    signalLabel: string,
};

function formatClock(ms: number): string {
    const d = new Date(ms);
    const hh = String(d.getHours()).padStart(2, "0");
    const mm = String(d.getMinutes()).padStart(2, "0");
    return `${hh}:${mm}`;
}

export function buildChannelBanner(input: {
    serviceName: string,
    channelName?: string,
    program?: ProgramSummary | null,
    signal?: SignalQuality | null,
    nowMs: number,
}): ChannelBanner {
    const program = input.program ?? null;
    const genre = genreInfo(program?.genreLevel1);
    const progress = program
        ? programProgress(program.startMs, program.durationSeconds, input.nowMs)
        : { ratio: 0 };
    return {
        serviceName: input.serviceName,
        channelName: input.channelName ?? "",
        title: program?.title ?? "",
        genreName: program ? genre.name : "",
        genreColor: genre.color,
        timeRange: program
            ? `${formatClock(program.startMs)}–${formatClock(program.startMs + program.durationSeconds * 1000)}`
            : "",
        progressPercent: Math.round(Math.max(0, Math.min(1, progress.ratio)) * 100),
        signalLabel: input.signal?.label ?? "",
    };
}

// ---------------------------------------------------------------
// 番組の付加情報バッジ・出演者抽出・おすすめ・おまかせ候補。
// いずれも放送SI由来の情報と手元の履歴・予約だけから作る。
// ---------------------------------------------------------------
export type ProgramAudioSummary = {
    componentType?: number | null,
    flags?: number | null,
    languageCode?: string,
    text?: string,
};

export type ProgramDetailSummary = ProgramSummary & {
    extendedText?: string,
    freeCaMode?: number | null,
    runningStatus?: number | null,
    subtitleAvailable?: boolean,
    videoCount?: number | null,
    audio?: ProgramAudioSummary[],
    eventGroupCount?: number | null,
};

const audioTypeLabels: Record<number, string> = {
    1: "モノラル",
    2: "主+副",
    3: "ステレオ",
    9: "5.1ch",
};

export function programBadges(program: ProgramDetailSummary): string[] {
    const badges: string[] = [];
    const add = (label: string) => {
        if (label && !badges.includes(label)) {
            badges.push(label);
        }
    };
    if (program.subtitleAvailable) {
        add("字幕");
    }
    const audio = program.audio ?? [];
    if (audio.length > 1) {
        add("マルチ音声");
    }
    for (const a of audio) {
        if ((a.flags ?? 0) & 0x01) {
            add("二ヶ国語");
        }
        add(audioTypeLabels[a.componentType ?? -1] ?? "");
        if (a.text) {
            add(a.text.slice(0, 16));
        }
    }
    if ((program.videoCount ?? 0) > 1) {
        add("マルチ映像");
    }
    if ((program.eventGroupCount ?? 0) > 0) {
        add("関連番組");
    }
    if (program.freeCaMode === 0) {
        add("無料");
    } else if (program.freeCaMode === 1) {
        add("有料");
    }
    return badges.slice(0, 8);
}

// 拡張テキストの見出し行 (【出演】等) から名前らしい部分を取り出す。
export function extractCastNames(extendedText: unknown, limit = 12): string[] {
    if (typeof extendedText !== "string" || extendedText.trim() === "") {
        return [];
    }
    const names: string[] = [];
    const lines = extendedText.split(/\r?\n/);
    let inCast = false;
    for (const rawLine of lines) {
        const line = rawLine.trim();
        const heading = /^【([^】]+)】\s*(.*)$/.exec(line);
        if (heading) {
            inCast = /出演|キャスト|ゲスト|声の出演|司会/.test(heading[1]);
            if (inCast && heading[2]) {
                for (const part of heading[2].split(/[、,・／/]/)) {
                    const name = part.replace(/\(.*?\)|（.*?）/g, "").trim();
                    if (name && name.length <= 24 && !names.includes(name)) {
                        names.push(name);
                    }
                }
            }
            continue;
        }
        if (!inCast || line === "") {
            continue;
        }
        for (const part of line.split(/[、,・／/]/)) {
            const name = part.replace(/\(.*?\)|（.*?）/g, "").trim();
            if (name && name.length <= 24 && !names.includes(name)) {
                names.push(name);
            }
        }
        if (names.length >= limit) {
            break;
        }
    }
    return names.slice(0, Math.max(1, limit));
}

export type Recommendation = {
    program: ProgramDetailSummary,
    score: number,
    reasons: string[],
};

export type RecommendationInput = {
    programs: ProgramDetailSummary[],
    history?: ViewingHistoryEntry[],
    reservedPrograms?: ProgramDetailSummary[],
    nowMs: number,
    limit?: number,
};

// 視聴履歴のサービス傾向と、予約済み番組のジャンル・題名傾向から
// これから始まる番組をおすすめ順に並べる。外部データは使わない。
export function recommendPrograms(input: RecommendationInput): Recommendation[] {
    const limit = Math.max(1, Math.min(50, Math.floor(input.limit ?? 10)));
    const serviceScore = new Map<string, number>();
    for (const h of input.history ?? []) {
        const key = `${h.originalNetworkId}.${h.transportStreamId}.${h.serviceId}`;
        serviceScore.set(key, (serviceScore.get(key) ?? 0) + Math.min(10, h.watchCount));
        if (h.serviceName) {
            serviceScore.set(`name:${normalizeSearchText(h.serviceName)}`,
                (serviceScore.get(`name:${normalizeSearchText(h.serviceName)}`) ?? 0) + Math.min(10, h.watchCount));
        }
    }
    const genreScore = new Map<number, number>();
    const reservedTitles = new Set<string>();
    for (const p of input.reservedPrograms ?? []) {
        if (p.genreLevel1 != null) {
            genreScore.set(p.genreLevel1, (genreScore.get(p.genreLevel1) ?? 0) + 3);
        }
        reservedTitles.add(normalizeSearchText(p.title));
    }
    const results: Recommendation[] = [];
    for (const program of input.programs) {
        const endMs = program.startMs + program.durationSeconds * 1000;
        if (endMs <= input.nowMs) {
            continue;
        }
        if (reservedTitles.has(normalizeSearchText(program.title))
            && program.startMs <= input.nowMs) {
            continue;
        }
        let score = 0;
        const reasons: string[] = [];
        const byName = program.serviceName
            ? serviceScore.get(`name:${normalizeSearchText(program.serviceName)}`) ?? 0
            : 0;
        if (byName > 0) {
            score += Math.min(20, byName * 2);
            reasons.push("よく見るサービス");
        }
        if (program.genreLevel1 != null && (genreScore.get(program.genreLevel1) ?? 0) > 0) {
            score += Math.min(15, (genreScore.get(program.genreLevel1) ?? 0) * 2);
            reasons.push(`予約傾向: ${genreInfo(program.genreLevel1).name}`);
        }
        if (score === 0) {
            continue;
        }
        if (program.startMs <= input.nowMs) {
            score += 5;
            reasons.push("放送中");
        } else if (program.startMs - input.nowMs <= 60 * 60 * 1000) {
            score += 3;
            reasons.push("まもなく開始");
        }
        if (score > 0) {
            results.push({ program, score, reasons });
        }
    }
    results.sort((a, b) => b.score - a.score || a.program.startMs - b.program.startMs);
    return results.slice(0, limit);
}

export type AutoRecordRule = {
    keywords: string[],
    genreLevel1?: number | null,
};

// おまかせ候補: キーワード／ジャンル条件に合う未来の番組を拾う。
// 実際に予約するかどうかは呼び出し側が決める (ここでは候補列挙のみ)。
export function autoRecordCandidates(
    programs: ProgramDetailSummary[],
    rules: AutoRecordRule[],
    nowMs: number,
    limit = 20,
): ProgramDetailSummary[] {
    const seen = new Set<string>();
    const results: ProgramDetailSummary[] = [];
    for (const program of [...programs].sort((a, b) => a.startMs - b.startMs)) {
        if (program.startMs + program.durationSeconds * 1000 <= nowMs) {
            continue;
        }
        const key = `${program.startMs}:${normalizeSearchText(program.title)}`;
        if (seen.has(key)) {
            continue;
        }
        const haystack = normalizeSearchText(
            `${program.title} ${program.text ?? ""} ${program.extendedText ?? ""}`);
        const matched = rules.some((rule) => {
            if (rule.genreLevel1 != null && program.genreLevel1 !== rule.genreLevel1) {
                return false;
            }
            const keywords = rule.keywords.map(normalizeSearchText).filter((k) => k.length > 0);
            return keywords.length === 0
                ? rule.genreLevel1 != null
                : keywords.every((k) => haystack.includes(k));
        });
        if (matched) {
            seen.add(key);
            results.push(program);
            if (results.length >= Math.max(1, Math.min(100, limit))) {
                break;
            }
        }
    }
    return results;
}

export type RecordingEntry = {
    fileName: string,
    sizeBytes: number,
    modifiedMs: number,
    pinned?: boolean,
};

// 残量がしきい値を下回ったときに消す候補 (古い順、ピン留め除外)。
// 実際の削除は行わない。候補の提示だけに使う。
export function recordingCleanupCandidates(
    recordings: RecordingEntry[],
    freeBytes: number,
    thresholdBytes: number,
): RecordingEntry[] {
    if (!Number.isFinite(freeBytes) || !Number.isFinite(thresholdBytes)
        || freeBytes >= thresholdBytes) {
        return [];
    }
    let needed = thresholdBytes - freeBytes;
    const candidates: RecordingEntry[] = [];
    for (const rec of [...recordings].sort((a, b) => a.modifiedMs - b.modifiedMs)) {
        if (needed <= 0) {
            break;
        }
        if (rec.pinned) {
            continue;
        }
        candidates.push(rec);
        needed -= Math.max(0, rec.sizeBytes);
    }
    return candidates;
}

export function sortRecordings(
    recordings: RecordingEntry[],
    order: "newest" | "oldest" | "largest" | "name" = "newest",
): RecordingEntry[] {
    const list = [...recordings];
    switch (order) {
        case "oldest":
            return list.sort((a, b) => a.modifiedMs - b.modifiedMs);
        case "largest":
            return list.sort((a, b) => b.sizeBytes - a.sizeBytes);
        case "name":
            return list.sort((a, b) => a.fileName.localeCompare(b.fileName, "ja"));
        default:
            return list.sort((a, b) => b.modifiedMs - a.modifiedMs);
    }
}

// ---------------------------------------------------------------
// EPG取得用のUser-Agent組み立て。
// 上書き指定があればそれを優先し、無ければ受信機情報から組み立てる。
// ブラウザのfetchではUser-Agentヘッダを設定できないため、実際に
// 送るかどうかはネイティブ側の取得経路に委ねる。
// ---------------------------------------------------------------
export type EpgUserAgentInput = {
    makerId?: unknown,
    modelName?: unknown,
    browserVersion?: unknown,
    override?: unknown,
};

function uaToken(value: unknown, fallback: string): string {
    if (typeof value !== "string" && typeof value !== "number") {
        return fallback;
    }
    // ヘッダ注入や区切り文字の混入を防ぐ
    const text = String(value).replace(/[\r\n;()]/g, " ").replace(/\s+/g, " ").trim();
    return text === "" ? fallback : text;
}

export function formatMakerId(value: unknown): string {
    const text = uaToken(value, "0");
    if (/^\d+$/.test(text)) {
        return text.padStart(6, "0");
    }
    // 16進表記らしいものは10進の6桁へ寄せる
    if (/^0x[0-9a-f]+$/i.test(text)) {
        return String(Number.parseInt(text, 16)).padStart(6, "0");
    }
    return text;
}

export function buildEpgUserAgent(input: EpgUserAgentInput = {}): string {
    if (typeof input.override === "string") {
        const override = input.override.replace(/[\r\n]+/g, " ").trim();
        if (override !== "") {
            return override;
        }
    }
    const model = uaToken(input.modelName, "Unknown");
    const maker = formatMakerId(input.makerId);
    const version = uaToken(input.browserVersion, "1.0.0").replace(/\s+/g, "");
    return `${model} EPG/1.0 (4K,4K;${maker};${model};0001;0001;) TVTDataBroadcastingHybrid/${version}`;
}

// ---------------------------------------------------------------
// 時刻指定予約と、番組表の変更への予約追随。
// ---------------------------------------------------------------

// 番組に紐付かない時刻指定予約を作る。serviceRefはサービスを特定できる
// 参照 (EventReference相当のオブジェクトまたはarib://形式) で、
// eventId/seriesIdは保持しない。開始時刻が取れなければnull。
export function makeTimedReservation(
    kind: ReservationKind,
    serviceRef: unknown,
    startMs: unknown,
    durationSeconds?: unknown,
): Reservation | null {
    const ref = parseEventReference(serviceRef, {});
    const start = parseTimeMillis(startMs);
    if (ref == null || start == null || start <= 0) {
        return null;
    }
    const duration = finiteNumber(durationSeconds);
    const assumed = kind === "record" && !(duration != null && duration > 0);
    return {
        originalNetworkId: ref.originalNetworkId,
        transportStreamId: ref.transportStreamId,
        serviceId: ref.serviceId,
        eventId: null,
        seriesId: null,
        kind,
        startTimeUnixMillis: start,
        durationSeconds: duration != null && duration > 0
            ? Math.trunc(duration)
            : assumed ? DEFAULT_RECORD_DURATION_SECONDS : null,
        expireTimeUnixMillis: null,
        series: false,
        timed: true,
        durationAssumed: assumed,
    };
}

export type FollowableProgram = {
    originalNetworkId?: number | null,
    transportStreamId?: number | null,
    serviceId?: number | null,
    eventId?: number | null,
    startMs: number,
    durationSeconds: number,
    [key: string]: unknown,
};

export type FollowReservationOptions = {
    // falseなら一切追随しない (設定で無効化された場合)
    enabled?: boolean,
    // 延長として許容する上限秒数 (既定2時間)。超えた分は切り詰める。
    maxExtensionSeconds?: number,
    // 開始時刻が前倒しされてよい上限秒数 (既定1時間)。
    // これを超えて過去側へずれた番組には追随しない。
    maxStartAdvanceSeconds?: number,
    // 現在時刻。渡された場合、開始が大きく過去になった番組には追随しない。
    nowMs?: number,
};

export type ReservationFollowChange = {
    before: Reservation,
    after: Reservation,
};

export type FollowReservationResult = {
    reservations: Reservation[],
    changed: boolean,
    changes: ReservationFollowChange[],
};

function programIdField(program: FollowableProgram, camel: string, snake: string): number | null {
    const value = finiteNumber(program[camel] ?? program[snake]);
    return value != null && Number.isInteger(value) && value >= 0 ? value : null;
}

// eventIdとサービスが一致する番組の開始・長さへ予約を追随させる。
// 時刻指定予約・シリーズ予約・eventId不明の予約は対象外。
// 安全側の規則:
//  - サービスIDが取れない番組とは一致させない
//  - 開始が上限を超えて前倒しされた、または現在より大きく過去になった
//    番組には追随しない (別番組への誤追随や過去予約化を防ぐ)
//  - 長さの延長は上限で切り詰める。短縮はそのまま追随する。
export function followReservationChanges(
    reservations: Reservation[],
    programs: FollowableProgram[],
    options: FollowReservationOptions = {},
): FollowReservationResult {
    if (options.enabled === false) {
        return { reservations: [...reservations], changed: false, changes: [] };
    }
    const maxExtension = Math.max(0, Math.floor(options.maxExtensionSeconds ?? 2 * 60 * 60));
    const maxAdvance = Math.max(0, Math.floor(options.maxStartAdvanceSeconds ?? 60 * 60));
    const nowMs = finiteNumber(options.nowMs);
    const changes: ReservationFollowChange[] = [];
    const result = reservations.map((reservation) => {
        if (reservation.timed || reservation.series || reservation.seriesId != null
            || reservation.eventId == null || reservation.startTimeUnixMillis == null) {
            return reservation;
        }
        const program = programs.find((p) => {
            const eventId = programIdField(p, "eventId", "event_id");
            const serviceId = programIdField(p, "serviceId", "service_id");
            if (eventId !== reservation.eventId || serviceId !== reservation.serviceId) {
                return false;
            }
            const onid = programIdField(p, "originalNetworkId", "original_network_id");
            const tsid = programIdField(p, "transportStreamId", "transport_stream_id");
            if (onid != null && onid !== reservation.originalNetworkId) {
                return false;
            }
            if (tsid != null && tsid !== reservation.transportStreamId) {
                return false;
            }
            return Number.isFinite(p.startMs) && Number.isFinite(p.durationSeconds) && p.durationSeconds > 0;
        });
        if (program == null) {
            return reservation;
        }
        const oldStart = reservation.startTimeUnixMillis;
        const newStart = Math.trunc(program.startMs);
        if (oldStart - newStart > maxAdvance * 1000) {
            return reservation;
        }
        if (nowMs != null && oldStart >= nowMs && newStart < nowMs - 60_000) {
            return reservation;
        }
        let newDuration = Math.trunc(program.durationSeconds);
        if (reservation.durationSeconds != null && !reservation.durationAssumed) {
            newDuration = Math.min(newDuration, reservation.durationSeconds + maxExtension);
        }
        if (newStart === oldStart && newDuration === reservation.durationSeconds) {
            return reservation;
        }
        const after: Reservation = {
            ...reservation,
            startTimeUnixMillis: newStart,
            durationSeconds: newDuration,
            durationAssumed: false,
        };
        changes.push({ before: reservation, after });
        return after;
    });
    return { reservations: result, changed: changes.length > 0, changes };
}

// ---------------------------------------------------------------
// 字幕の言語・音声モード設定。
// ---------------------------------------------------------------
export type CaptionAudioMode = "main" | "sub" | "main-sub";

export type CaptionSettings = {
    language: string,
    audioMode: CaptionAudioMode,
};

// 言語コードの主サブタグ (2-3文字小文字) だけを取り出す。不正ならnull。
export function normalizeCaptionLanguage(value: unknown): string | null {
    if (typeof value !== "string") {
        return null;
    }
    const match = /^([a-z]{2,3})(?:[-_][a-z0-9]{2,8})*$/i.exec(value.trim());
    return match ? match[1].toLowerCase() : null;
}

export function resolveCaptionSettings(input: {
    language?: unknown,
    audioMode?: unknown,
    captionLanguage?: unknown,
    captionAudioMode?: unknown,
} = {}): CaptionSettings {
    const language = normalizeCaptionLanguage(input.language ?? input.captionLanguage) ?? "ja";
    const rawMode = typeof (input.audioMode ?? input.captionAudioMode) === "string"
        ? String(input.audioMode ?? input.captionAudioMode).trim().toLowerCase()
        : "";
    const audioMode: CaptionAudioMode = rawMode === "sub" || rawMode === "main-sub" ? rawMode : "main";
    return { language, audioMode };
}

// 指定言語に一致するcueがあればそれだけを、無ければ全体を返す。
// 言語不明 (lang無し) のcueは、一致するものがある場合は含めない。
export function selectCaptionCues<T extends { lang?: string | null }>(cues: T[], language: unknown): T[] {
    const wanted = normalizeCaptionLanguage(language) ?? "ja";
    const matched = cues.filter((cue) => normalizeCaptionLanguage(cue.lang ?? undefined) === wanted);
    return matched.length > 0 ? matched : [...cues];
}

// ---------------------------------------------------------------
// DRCSグリフのキャッシュ基盤。
// 注意: 現時点では実グリフの供給元 (DRCSパターンを受け取って描画する
// 経路) が未接続のため、ここではキャッシュと保存・復元だけを用意する。
// 供給元が繋がったら set() で data URL 等を入れて使う想定。
// ---------------------------------------------------------------
export type DrcsGlyphKeyParts = {
    code: number | string,
    width?: number,
    height?: number,
    foreground?: string,
    background?: string,
};

export type DrcsGlyphEntry = {
    key: string,
    data: string,
    updatedMs: number,
};

export interface GlyphStorage {
    getItem(key: string): string | null;
    setItem(key: string, value: string): void;
    removeItem?(key: string): void;
}

export const DRCS_GLYPH_CACHE_STORAGE_KEY = "drcs-glyph-cache-v1";
export const DRCS_GLYPH_CACHE_DEFAULT_LIMIT = 256;

export class DrcsGlyphCache {
    private readonly entries = new Map<string, DrcsGlyphEntry>();
    readonly limit: number;

    constructor(limit: number = DRCS_GLYPH_CACHE_DEFAULT_LIMIT) {
        this.limit = Math.max(1, Math.min(4096, Math.floor(limit) || DRCS_GLYPH_CACHE_DEFAULT_LIMIT));
    }

    static keyFor(parts: DrcsGlyphKeyParts): string {
        return [
            String(parts.code),
            parts.width ?? "",
            parts.height ?? "",
            parts.foreground ?? "",
            parts.background ?? "",
        ].join(":");
    }

    get size(): number {
        return this.entries.size;
    }

    get(parts: DrcsGlyphKeyParts | string): string | null {
        const key = typeof parts === "string" ? parts : DrcsGlyphCache.keyFor(parts);
        const entry = this.entries.get(key);
        if (entry == null) {
            return null;
        }
        // LRU: 参照したものを末尾へ移す
        this.entries.delete(key);
        this.entries.set(key, entry);
        return entry.data;
    }

    has(parts: DrcsGlyphKeyParts | string): boolean {
        const key = typeof parts === "string" ? parts : DrcsGlyphCache.keyFor(parts);
        return this.entries.has(key);
    }

    set(parts: DrcsGlyphKeyParts | string, data: string, nowMs: number = Date.now()): void {
        if (typeof data !== "string" || data === "") {
            return;
        }
        const key = typeof parts === "string" ? parts : DrcsGlyphCache.keyFor(parts);
        this.entries.delete(key);
        this.entries.set(key, { key, data, updatedMs: nowMs });
        while (this.entries.size > this.limit) {
            const oldest = this.entries.keys().next().value;
            if (oldest == null) {
                break;
            }
            this.entries.delete(oldest);
        }
    }

    delete(parts: DrcsGlyphKeyParts | string): boolean {
        const key = typeof parts === "string" ? parts : DrcsGlyphCache.keyFor(parts);
        return this.entries.delete(key);
    }

    clear(): void {
        this.entries.clear();
    }

    serialize(): string {
        return JSON.stringify({ version: 1, entries: [...this.entries.values()] });
    }

    static deserialize(json: unknown, limit: number = DRCS_GLYPH_CACHE_DEFAULT_LIMIT): DrcsGlyphCache {
        const cache = new DrcsGlyphCache(limit);
        if (typeof json !== "string" || json === "") {
            return cache;
        }
        try {
            const parsed = JSON.parse(json);
            const list = Array.isArray(parsed?.entries) ? parsed.entries : [];
            for (const item of list) {
                if (item != null && typeof item.key === "string" && typeof item.data === "string") {
                    cache.set(item.key, item.data,
                        typeof item.updatedMs === "number" ? item.updatedMs : 0);
                }
            }
        } catch {
            return new DrcsGlyphCache(limit);
        }
        return cache;
    }

    saveToStorage(storage?: GlyphStorage | null, key: string = DRCS_GLYPH_CACHE_STORAGE_KEY): boolean {
        const target = storage ?? defaultGlyphStorage();
        if (target == null) {
            return false;
        }
        try {
            target.setItem(key, this.serialize());
            return true;
        } catch {
            // 容量超過等では保存を諦める (表示自体は継続できる)
            return false;
        }
    }

    static loadFromStorage(
        storage?: GlyphStorage | null,
        key: string = DRCS_GLYPH_CACHE_STORAGE_KEY,
        limit: number = DRCS_GLYPH_CACHE_DEFAULT_LIMIT,
    ): DrcsGlyphCache {
        const target = storage ?? defaultGlyphStorage();
        if (target == null) {
            return new DrcsGlyphCache(limit);
        }
        try {
            return DrcsGlyphCache.deserialize(target.getItem(key), limit);
        } catch {
            return new DrcsGlyphCache(limit);
        }
    }
}

function defaultGlyphStorage(): GlyphStorage | null {
    try {
        const storage = (globalThis as any).localStorage;
        return storage != null && typeof storage.getItem === "function" ? storage : null;
    } catch {
        return null;
    }
}

// ---------------------------------------------------------------
// ARIB外字のうち、確実に対応が分かるものだけを読みやすい文字へ変換する。
// 私用領域の割り当ては番組記号の範囲に限り、根拠の曖昧なものは入れない。
// 変換できない文字はそのまま残す。
// ---------------------------------------------------------------
const aribGaijiPrivateUse: Record<number, string> = {
    0xe085: "\u{FA11}", // 追加漢字の異体字
    0xe0fd: "[手]",
    0xe0fe: "[字]",
    0xe0ff: "[双]",
    0xe180: "[デ]",
    0xe182: "[二]",
    0xe183: "[多]",
    0xe184: "[解]",
    0xe185: "[SS]",
    0xe18c: "[映]",
    0xe192: "[再]",
    0xe193: "[新]",
    0xe194: "[初]",
    0xe195: "[終]",
    0xe196: "[生]",
    0xe198: "[声]",
    0xe19b: "㊙",
    0xe19c: "ほか",
};

const aribGaijiBracket: Record<string, string> = {
    "晴": "☀",
    "晴れ": "☀",
    "曇": "☁",
    "曇り": "☁",
    "雨": "☂",
    "雪": "☃",
    "積雪": "⛄",
    "大雪": "⛇",
    "雷": "⚡",
    "雷雨": "⛈",
    "にわか雨": "☔",
    "曇時々晴": "⛅",
    "曇のち晴": "⛅",
};

export function convertAribGaiji(text: string): string {
    if (typeof text !== "string" || text === "") {
        return text;
    }
    let result = "";
    for (const char of text) {
        const code = char.codePointAt(0) ?? 0;
        result += aribGaijiPrivateUse[code] ?? char;
    }
    result = result.replace(/[\[［]([^\]］]{1,8})[\]］]/g, (whole, inner: string) =>
        aribGaijiBracket[inner] ?? whole);
    return result;
}

// ---------------------------------------------------------------
// 録画ファイルに対するサムネイル候補ファイル名。
// 同名の画像、.thumb付き、元ファイル名+画像拡張子の順に返す。
// 実際の存在確認は呼び出し側が行う。
// ---------------------------------------------------------------
export function thumbnailCandidateNames(fileName: string): string[] {
    if (typeof fileName !== "string" || fileName.trim() === "") {
        return [];
    }
    const text = fileName.trim();
    const slash = Math.max(text.lastIndexOf("/"), text.lastIndexOf("\\"));
    const dir = slash >= 0 ? text.slice(0, slash + 1) : "";
    const name = slash >= 0 ? text.slice(slash + 1) : text;
    if (name === "") {
        return [];
    }
    const dot = name.lastIndexOf(".");
    const base = dot > 0 ? name.slice(0, dot) : name;
    const candidates = [
        `${base}.jpg`,
        `${base}.png`,
        `${base}.webp`,
        `${base}.thumb.jpg`,
        `${base}.thumb.png`,
        `${base}.thumb.webp`,
        `${name}.jpg`,
        `${name}.png`,
        `${name}.webp`,
    ];
    return [...new Set(candidates)].map((candidate) => dir + candidate);
}

// ---------------------------------------------------------------
// SDTT (ソフトウェアダウンロード告知) セクションの最小パーサ。
// ヘッダ部の取れる範囲だけを返し、コンテンツループ内部の解釈はしない。
// 形式が合わない場合はnull。
// ---------------------------------------------------------------
export type SdttNotice = {
    tableId: number,
    sectionLength: number,
    // table_id_extension。maker_id (上位8bit) とmodel_id (下位8bit) の組。
    tableIdExtension: number,
    makerId: number,
    modelId: number,
    versionNumber: number,
    currentNextIndicator: boolean,
    sectionNumber: number,
    lastSectionNumber: number,
    originalNetworkId: number,
    transportStreamId: number,
    serviceId: number,
    contentsCount: number,
    // 全受信機共通データ向けの割り当てかどうか
    updateKind: "common" | "receiver",
    crcValid: boolean | null,
};

function mpegCrc32(bytes: Uint8Array, length: number): number {
    let crc = 0xffffffff;
    for (let i = 0; i < length; i++) {
        crc ^= bytes[i] << 24;
        for (let bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80000000) !== 0 ? ((crc << 1) ^ 0x04c11db7) : (crc << 1);
            crc >>>= 0;
        }
    }
    return crc >>> 0;
}

export function parseSdttSection(bytes: Uint8Array | number[] | null | undefined): SdttNotice | null {
    if (bytes == null) {
        return null;
    }
    const data = bytes instanceof Uint8Array ? bytes : Uint8Array.from(bytes);
    // ヘッダ15バイト + CRC4バイトが最低限必要
    if (data.length < 19 || data[0] !== 0xc3) {
        return null;
    }
    if ((data[1] & 0x80) === 0) {
        return null;
    }
    const sectionLength = ((data[1] & 0x0f) << 8) | data[2];
    const totalLength = 3 + sectionLength;
    if (sectionLength < 16 || data.length < totalLength) {
        return null;
    }
    const u16 = (offset: number) => (data[offset] << 8) | data[offset + 1];
    const tableIdExtension = u16(3);
    const crcValid = mpegCrc32(data, totalLength) === 0;
    return {
        tableId: data[0],
        sectionLength,
        tableIdExtension,
        makerId: data[3],
        modelId: data[4],
        versionNumber: (data[5] >> 1) & 0x1f,
        currentNextIndicator: (data[5] & 0x01) !== 0,
        sectionNumber: data[6],
        lastSectionNumber: data[7],
        originalNetworkId: u16(8),
        transportStreamId: u16(10),
        serviceId: u16(12),
        contentsCount: data[14],
        updateKind: tableIdExtension === 0xfffe || tableIdExtension === 0xfffc ? "common" : "receiver",
        crcValid,
    };
}

// 同じSDTT通知を繰り返し表示しないための重複抑止。
// 保持期限を過ぎたものは再び通知してよい。
export class SdttNoticeDeduper {
    private readonly seen = new Map<string, number>();
    readonly ttlMs: number;
    readonly limit: number;

    constructor(ttlMs: number = 24 * 60 * 60 * 1000, limit: number = 128) {
        this.ttlMs = Math.max(0, Math.floor(ttlMs) || 0);
        this.limit = Math.max(1, Math.floor(limit) || 128);
    }

    static keyFor(notice: SdttNotice | string): string {
        if (typeof notice === "string") {
            return notice;
        }
        return [
            notice.originalNetworkId,
            notice.transportStreamId,
            notice.serviceId,
            notice.tableIdExtension,
            notice.versionNumber,
            notice.sectionNumber,
            notice.contentsCount,
        ].join(":");
    }

    // 通知してよければtrueを返し、記録する。期限内の重複はfalse。
    shouldNotify(notice: SdttNotice | string, nowMs: number = Date.now()): boolean {
        this.prune(nowMs);
        const key = SdttNoticeDeduper.keyFor(notice);
        if (this.seen.has(key)) {
            return false;
        }
        this.seen.set(key, nowMs);
        while (this.seen.size > this.limit) {
            const oldest = this.seen.keys().next().value;
            if (oldest == null) {
                break;
            }
            this.seen.delete(oldest);
        }
        return true;
    }

    prune(nowMs: number = Date.now()): void {
        for (const [key, seenMs] of this.seen) {
            if (nowMs - seenMs >= this.ttlMs) {
                this.seen.delete(key);
            }
        }
    }

    clear(): void {
        this.seen.clear();
    }

    get size(): number {
        return this.seen.size;
    }
}

// ---------------------------------------------------------------
// アクセシビリティ設定 (字幕拡大・高コントラスト・音声ガイド)。
// ---------------------------------------------------------------
export type AccessibilitySettings = {
    captionScale: number,
    highContrast: boolean,
    audioGuide: boolean,
};

function booleanSetting(value: unknown, fallback: boolean): boolean {
    if (typeof value === "boolean") {
        return value;
    }
    if (typeof value === "number") {
        return value !== 0;
    }
    if (typeof value === "string") {
        const text = value.trim().toLowerCase();
        if (["1", "true", "on", "yes"].includes(text)) {
            return true;
        }
        if (["0", "false", "off", "no", ""].includes(text)) {
            return false;
        }
    }
    return fallback;
}

export function resolveAccessibilitySettings(input: {
    captionScale?: unknown,
    highContrast?: unknown,
    audioGuide?: unknown,
    accessibilityCaptionScale?: unknown,
    accessibilityHighContrast?: unknown,
} = {}): AccessibilitySettings {
    const scale = finiteNumber(input.captionScale ?? input.accessibilityCaptionScale);
    return {
        captionScale: scale == null ? 100 : Math.max(50, Math.min(200, Math.round(scale))),
        highContrast: booleanSetting(input.highContrast ?? input.accessibilityHighContrast, false),
        audioGuide: booleanSetting(input.audioGuide, false),
    };
}

// 字幕オーバーレイへ当てるCSS。対象は .arib-caption-overlay と
// [data-caption-overlay]。拡大は基準フォントサイズへの倍率として出す。
export function accessibilityCss(settings: AccessibilitySettings): string {
    const scale = Math.max(50, Math.min(200, Math.round(settings.captionScale || 100)));
    const lines = [
        `:root { --arib-caption-scale: ${scale / 100}; }`,
        `.arib-caption-overlay, [data-caption-overlay] { font-size: calc(32px * ${scale / 100}); }`,
    ];
    if (settings.highContrast) {
        lines.push(
            `.arib-caption-overlay, [data-caption-overlay] { color: #ffff00 !important; background: #000 !important; text-shadow: none !important; padding: 0.1em 0.4em; }`,
            `.arib-info-overlay, [data-info-overlay] { color: #fff !important; background: #000 !important; outline: 3px solid #ffff00; }`,
        );
    }
    return lines.join("\n");
}

export type SpeakTextOptions = {
    enabled?: boolean,
    lang?: string,
    interrupt?: boolean,
    // テストや差し替え用。未指定ならglobalThis.speechSynthesisを使う。
    synth?: {
        speak(utterance: unknown): void,
        cancel?: () => void,
    } | null,
    createUtterance?: (text: string) => { lang?: string },
};

// 音声ガイド用の読み上げ。speechSynthesisが無ければ何もしない (false)。
export function speakText(text: string, options: SpeakTextOptions = {}): boolean {
    const trimmed = typeof text === "string" ? text.replace(/\s+/g, " ").trim() : "";
    if (options.enabled === false || trimmed === "") {
        return false;
    }
    const synth = options.synth !== undefined
        ? options.synth
        : (globalThis as any).speechSynthesis ?? null;
    if (synth == null || typeof synth.speak !== "function") {
        return false;
    }
    let utterance: { lang?: string };
    if (options.createUtterance != null) {
        utterance = options.createUtterance(trimmed);
    } else if (typeof (globalThis as any).SpeechSynthesisUtterance === "function") {
        utterance = new (globalThis as any).SpeechSynthesisUtterance(trimmed);
    } else {
        return false;
    }
    utterance.lang = options.lang ?? "ja-JP";
    if (options.interrupt && typeof synth.cancel === "function") {
        synth.cancel();
    }
    synth.speak(utterance);
    return true;
}

// ---------------------------------------------------------------
// CSボード／受信機メッセージ／放送メール (お知らせ) の保持モデル。
// 本文はカード/CAS側で処理された結果を外部から受け取る前提で、
// ここでは種別分け・重複抑止・既読・保持期限だけを扱う。
// ---------------------------------------------------------------
export type NoticeKind = "cs-board" | "receiver" | "broadcast-mail";
// auto=受信時に自動表示、manual=一覧を開いたときだけ表示
export type NoticeDisplayMode = "auto" | "manual";

export type NoticeMessage = {
    id: string,
    kind: NoticeKind,
    title: string,
    body: string,
    receivedAtUnixMillis: number,
    read: boolean,
    displayMode: NoticeDisplayMode,
    // 送信元名 (放送局名等。任意)
    source?: string,
};

export const NOTICE_KIND_LABELS: Record<NoticeKind, string> = {
    "cs-board": "CSボード",
    "receiver": "受信機メッセージ",
    "broadcast-mail": "放送メール",
};
export const NOTICE_DEFAULT_LIMIT = 100;
export const NOTICE_DEFAULT_RETENTION_DAYS = 30;

export function resolveNoticeKind(value: unknown): NoticeKind | null {
    if (typeof value !== "string") {
        return null;
    }
    const text = value.trim().toLowerCase();
    if (text === "cs-board" || text === "csboard" || text === "cs") {
        return "cs-board";
    }
    if (text === "receiver" || text === "receiver-message") {
        return "receiver";
    }
    if (text === "broadcast-mail" || text === "mail") {
        return "broadcast-mail";
    }
    return null;
}

function noticeText(value: unknown, limit: number): string {
    return typeof value === "string" ? value.trim().slice(0, limit) : "";
}

// 外部投入・保存ファイルの1件を検証して正規化する。不正ならnull。
// idが無い場合は種別・受信時刻・題名・本文から決定的に作る (重複抑止用)。
export function normalizeNoticeMessage(
    input: unknown,
    nowMs: number = Date.now(),
): NoticeMessage | null {
    if (input == null || typeof input !== "object") {
        return null;
    }
    const value = input as any;
    const kind = resolveNoticeKind(value.kind);
    const title = noticeText(value.title, 256);
    const body = noticeText(value.body, 4096);
    if (kind == null || (title === "" && body === "")) {
        return null;
    }
    const received = parseTimeMillis(value.receivedAtUnixMillis ?? value.receivedAt);
    const receivedAtUnixMillis = received != null && received > 0 ? received : nowMs;
    let id = noticeText(value.id, 128);
    if (id === "") {
        id = [kind, receivedAtUnixMillis, title, body].join(":");
    }
    const notice: NoticeMessage = {
        id,
        kind,
        title: title === "" ? NOTICE_KIND_LABELS[kind] : title,
        body,
        receivedAtUnixMillis,
        read: value.read === true,
        displayMode: value.displayMode === "manual" ? "manual" : "auto",
    };
    const source = noticeText(value.source, 128);
    if (source !== "") {
        notice.source = source;
    }
    return notice;
}

export function normalizeNoticeMessages(value: unknown, nowMs: number = Date.now()): NoticeMessage[] {
    if (!Array.isArray(value)) {
        return [];
    }
    const seen = new Set<string>();
    const result: NoticeMessage[] = [];
    for (const item of value) {
        const notice = normalizeNoticeMessage(item, nowMs);
        if (notice != null && !seen.has(notice.id)) {
            seen.add(notice.id);
            result.push(notice);
        }
    }
    return sortNoticeMessages(result);
}

export function sortNoticeMessages(list: NoticeMessage[]): NoticeMessage[] {
    return [...list].sort((a, b) =>
        b.receivedAtUnixMillis - a.receivedAtUnixMillis || a.id.localeCompare(b.id));
}

// 保持期限と件数上限で古いものから落とす。retentionDays<=0は期限なし。
export function pruneNoticeMessages(
    list: NoticeMessage[],
    options: { nowMs?: number, retentionDays?: number, limit?: number } = {},
): NoticeMessage[] {
    const nowMs = options.nowMs ?? Date.now();
    const retentionDays = options.retentionDays ?? NOTICE_DEFAULT_RETENTION_DAYS;
    const limit = Math.max(1, Math.floor(options.limit ?? NOTICE_DEFAULT_LIMIT) || NOTICE_DEFAULT_LIMIT);
    const cutoff = retentionDays > 0 ? nowMs - retentionDays * 24 * 60 * 60 * 1000 : null;
    return sortNoticeMessages(list)
        .filter((n) => cutoff == null || n.receivedAtUnixMillis >= cutoff)
        .slice(0, limit);
}

// 追加する。同じidが既にあれば既存を保持し added=false (既読状態を戻さない)。
export function upsertNoticeMessage(
    list: NoticeMessage[],
    notice: NoticeMessage,
    options: { nowMs?: number, retentionDays?: number, limit?: number } = {},
): { list: NoticeMessage[], added: boolean } {
    if (list.some((n) => n.id === notice.id)) {
        return { list: pruneNoticeMessages(list, options), added: false };
    }
    return { list: pruneNoticeMessages([notice, ...list], options), added: true };
}

export function markNoticeMessagesRead(
    list: NoticeMessage[],
    ids?: string[] | null,
): NoticeMessage[] {
    const targets = ids == null ? null : new Set(ids);
    return list.map((n) => targets == null || targets.has(n.id) ? { ...n, read: true } : n);
}

export function unreadNoticeCount(list: NoticeMessage[], kind?: NoticeKind): number {
    return list.filter((n) => !n.read && (kind == null || n.kind === kind)).length;
}

// 受信時に自動表示してよいか。全体設定off・手動表示・既読は出さない。
export function shouldAutoDisplayNotice(
    notice: NoticeMessage,
    options: { enabled?: boolean, autoDisplay?: boolean } = {},
): boolean {
    return options.enabled !== false
        && options.autoDisplay !== false
        && notice.displayMode === "auto"
        && !notice.read;
}

// 一覧オーバーレイ用の行。未読には印を付け、本文は1行に畳む。
export function noticeListLines(list: NoticeMessage[], limit = 15): string[] {
    return sortNoticeMessages(list).slice(0, Math.max(1, limit)).map((n) => {
        const date = new Date(n.receivedAtUnixMillis);
        const stamp = Number.isFinite(date.getTime())
            ? `${date.getMonth() + 1}/${date.getDate()} ${String(date.getHours()).padStart(2, "0")}:${String(date.getMinutes()).padStart(2, "0")}`
            : "";
        const body = n.body.replace(/\s+/g, " ").trim();
        return `${n.read ? "" : "[未読] "}[${NOTICE_KIND_LABELS[n.kind]}] ${stamp} ${n.title}`
            + (body !== "" ? ` - ${body.slice(0, 120)}` : "");
    });
}
