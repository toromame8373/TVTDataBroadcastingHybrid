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
};

function finiteNumber(value: unknown): number | null {
    const n = typeof value === "string" ? Number(value) : value;
    return typeof n === "number" && Number.isFinite(n) ? n : null;
}

function idNumber(value: unknown, fallback: number | null): number | null {
    const n = finiteNumber(value);
    if (n == null || n < 0 || n > 0xffff) {
        return fallback;
    }
    return Math.trunc(n);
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
    return {
        ...ref,
        kind,
        startTimeUnixMillis: parseTimeMillis(startTime ?? (input as any)?.start_time ?? (input as any)?.startTime),
        durationSeconds: duration != null && duration > 0 ? Math.trunc(duration) : null,
        expireTimeUnixMillis: parseTimeMillis(expireTime ?? (input as any)?.expire_date ?? (input as any)?.expireTime),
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
    ].join(":");
}

export function sameReservationTarget(a: Reservation, b: Reservation): boolean {
    return a.kind === b.kind
        && a.originalNetworkId === b.originalNetworkId
        && a.transportStreamId === b.transportStreamId
        && a.serviceId === b.serviceId
        && (a.eventId == null || b.eventId == null || a.eventId === b.eventId)
        && (a.seriesId == null || b.seriesId == null || a.seriesId === b.seriesId)
        && (a.startTimeUnixMillis == null || b.startTimeUnixMillis == null
            || Math.abs(a.startTimeUnixMillis - b.startTimeUnixMillis) < 60_000);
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
// split: 丸ゴシック系と角ゴシック系を使い分ける (既定)
// shared: 丸ゴシック系の1書体を共通で使う (太字のウェイトは保持する)
export type FontAssignmentMode = "split" | "shared";

export function resolveFontAssignmentMode(value: unknown): FontAssignmentMode {
    return typeof value === "string" && value.trim().toLowerCase() === "shared" ? "shared" : "split";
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
    const boldRoundGothic = fontFaceSource(localFontFiles.boldRound, fallbackFontFiles.boldRound, roundLocalNames, basePath);
    const squareGothic = mode === "shared"
        ? roundGothic
        : fontFaceSource(localFontFiles.square, fallbackFontFiles.square, squareLocalNames, basePath);
    return { roundGothic, boldRoundGothic, squareGothic } as const;
}

// 字幕等、メインドキュメント側で使う@font-face定義。基準パスは既定で dist/
export function localFontFaceCss(basePath = "dist/"): string {
    const face = (family: string, weight: number, localFile: string, fallbackFile: string, localNames: string[]) =>
        `@font-face { font-family: '${family}'; font-weight: ${weight}; font-style: normal; font-display: swap; src: ${fontFaceSource(localFile, fallbackFile, localNames, basePath)}; }`;
    return [
        face(localFontFamilies.square, 400, localFontFiles.square, fallbackFontFiles.square, squareLocalNames),
        face(localFontFamilies.round, 400, localFontFiles.round, fallbackFontFiles.round, roundLocalNames),
        face(localFontFamilies.round, 700, localFontFiles.boldRound, fallbackFontFiles.boldRound, roundLocalNames),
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
