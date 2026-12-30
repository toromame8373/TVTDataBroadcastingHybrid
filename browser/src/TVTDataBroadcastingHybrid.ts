import type { ComponentPMT, ResponseMessage } from "web-bml/protocol";
import { BMLBrowser, BMLBrowserFontFace, EPG, Indicator, IP, InputApplication, InputCancelReason, InputCharacterType } from "web-bml";
import { decodeTS } from "web-bml/ts";
import { CaptionPlayer } from "./caption_player";
import { AITControlledAppHost, Html5AIT, Html5Application } from "./ait_controlled_app";
import { accessibilityCss, bmlFontSources, buildEpgUserAgent, convertAribGaiji, extractCastNames, followReservationChanges, fontStacksForMode, localFontFaceCss, makeReservation, normalizeReservations, parseEventReference, parseSdttSection, programBadges, removeReservation, resolveAccessibilitySettings, resolveCaptionSettings, resolveFontAssignmentMode, sameReservationTarget, SdttNoticeDeduper, speakText, upsertReservation, type AccessibilitySettings, type CaptionSettings, type FollowableProgram, type ProgramDetailSummary, type Reservation } from "./receiver_features";

declare global {
    interface Window {
        chrome: {
            webview: {
                postMessage(msg: any): any;
                addEventListener(type: string, listener: EventListenerOrEventListenerObject): void;
            }
        };
        sendMessage?(data: ToWebViewMessage): FromWebViewMessage | null;
        bmlBrowser?: BMLBrowser;
    }
}
function postMessage(message: FromWebViewMessage): void {
    window.chrome.webview.postMessage(message);
}

// 診断ログ (native側でHtml5Debug=1のときだけdebug.logへ記録される)。
// 同じ内容の連投は抑制する。URLはクエリを落として送る。
const diagLastSent = new Map<string, number>();
function diagLog(category: string, text: string): void {
    const line = `${category}: ${text}`.slice(0, 1000);
    const now = Date.now();
    if (now - (diagLastSent.get(line) ?? 0) < 5000) {
        return;
    }
    diagLastSent.set(line, now);
    try {
        window.chrome.webview.postMessage({ type: "diagLog", text: line });
    } catch {
    }
}
function diagStripUrl(url: string): string {
    const pos = url.search(/[?#]/);
    return pos < 0 ? url : url.slice(0, pos);
}

// 初期化途中の例外でメッセージを取りこぼさないよう、リスナは
// 最初に登録して初期化完了までキューに溜める。
type WebViewMessageHandler = (data: ToWebViewMessage, reply: (data: FromWebViewMessage) => void) => void;
let webViewMessageHandler: WebViewMessageHandler | null = null;
const pendingWebViewMessages: ToWebViewMessage[] = [];
function dispatchWebViewMessage(data: ToWebViewMessage, reply: (data: FromWebViewMessage) => void): void {
    if (webViewMessageHandler == null) {
        if (pendingWebViewMessages.length < 10000) {
            pendingWebViewMessages.push(data);
        }
        return;
    }
    try {
        webViewMessageHandler(data, reply);
    } catch (e) {
        console.error("webview message handler failed", e);
    }
}
try {
    window.chrome.webview.addEventListener("message", (ev: any) =>
        dispatchWebViewMessage(ev.data as ToWebViewMessage, window.chrome.webview.postMessage));
} catch (e) {
    console.error("webview listener registration failed", e);
}
// 付随初期化 (字幕・オーバーレイ・AudioContext・設定) の失敗で
// 本体初期化とリスナ到達を止めないための分離ヘルパー。
function safeInit<T>(name: string, init: () => T, fallback: T): T {
    try {
        return init();
    } catch (e) {
        console.error(`init failed: ${name}`, e);
        return fallback;
    }
}
function safeRun(name: string, run: () => void): void {
    try {
        run();
    } catch (e) {
        console.error(`failed: ${name}`, e);
    }
}

export class StatusBarIndicator implements Indicator {
    private readonly receivingStatusElement: HTMLElement;
    private readonly networkingStatusElement: HTMLElement;
    constructor(receivingStatusElement: HTMLElement, networkingStatusElement: HTMLElement) {
        this.receivingStatusElement = receivingStatusElement;
        this.networkingStatusElement = networkingStatusElement;
    }
    url = "";
    receiving = false;
    eventName: string | null = "";
    loading = false;
    networkingPost = false;
    private update() {
        postMessage({
            type: "status",
            loading: this.loading,
            url: this.url,
            receiving: this.receiving,
        });
        if (this.receiving) {
            this.receivingStatusElement.style.display = "";
        } else {
            this.receivingStatusElement.style.display = "none";
        }
        if (this.networkingPost) {
            this.networkingStatusElement.style.display = "";
        } else {
            this.networkingStatusElement.style.display = "none";
        }
    }
    public setUrl(name: string, loading: boolean): void {
        this.url = name;
        this.loading = loading;
        this.update();
    }
    public setReceivingStatus(receiving: boolean): void {
        this.receiving = receiving;
        this.update();
    }
    public setNetworkingGetStatus(get: boolean): void {

    }
    public setNetworkingPostStatus(post: boolean): void {
        this.networkingPost = post;
        this.update();
    }
    public setEventName(eventName: string | null): void {
        this.eventName = eventName;
        this.update();
    }
}

const params = new URLSearchParams(location.search);
const networkId = Number(params.get("networkId")) ?? undefined;
const serviceId = Number(params.get("serviceId")) ?? undefined;

// BML文書と動画と字幕が入る要素
const browserElement = document.getElementById("data-broadcasting-browser")!;
// 動画が入っている要素
const videoContainer = browserElement.querySelector(".arib-video-container") as HTMLElement;
// BML文書が入る要素
const contentElement = browserElement.querySelector(".data-broadcasting-browser-content") as HTMLElement;
// BML用フォント
// FontAssignmentMode設定 (起動URLのfontAssignment) で割り当てを切り替える
// split: 丸ゴシック系と角ゴシック系を使い分ける (既定)
// shared: 丸ゴシック系の1書体を共通で使う (太字のウェイトは保持する)
// pair: 角は別、丸と太丸は丸ファイル共用
const fontAssignmentMode = resolveFontAssignmentMode(
    params.get("fontAssignmentMode") ?? params.get("fontAssignment"));
const activeFontStacks = fontStacksForMode(fontAssignmentMode);
// resources/dist/ に置いたローカルフォント (local-square.ttf / local-round.ttf /
// local-bold-round.ttf) があれば優先し、無ければ従来のwoff2・システムフォントへ落ちる
const fontSources = bmlFontSources(fontAssignmentMode);
const roundGothic: BMLBrowserFontFace = { source: fontSources.roundGothic };
const boldRoundGothic: BMLBrowserFontFace = { source: fontSources.boldRoundGothic };
const squareGothic: BMLBrowserFontFace = { source: fontSources.squareGothic };
// 字幕などメインドキュメント側でも同じローカルフォントを使えるよう@font-faceを登録する
safeRun("localFontStyle", () => {
    const localFontStyle = document.createElement("style");
    localFontStyle.textContent = localFontFaceCss("dist/", fontAssignmentMode);
    document.head.append(localFontStyle);
});
const ccContainer = browserElement.querySelector(".arib-video-cc-container") as HTMLElement;
ccContainer.classList.add("arib-caption-overlay");
ccContainer.setAttribute("data-caption-overlay", "");
const player: CaptionPlayer = safeInit("CaptionPlayer",
    () => new CaptionPlayer(document.createElement("video"), ccContainer, activeFontStacks.roundGothic),
    {
        setCaptionSettings() { }, setAccessibilitySettings() { },
        setPRAAudioNode() { }, push() { }, updateTime() { },
        showCC() { }, hideCC() { },
    } as unknown as CaptionPlayer);

let captionSettings: CaptionSettings = safeInit("captionSettings", () => resolveCaptionSettings({
    language: params.get("captionLanguage"),
    audioMode: params.get("captionAudioMode"),
}), resolveCaptionSettings({}));
let accessibilitySettings: AccessibilitySettings = safeInit("accessibilitySettings", () => resolveAccessibilitySettings({
    captionScale: params.get("accessibilityCaptionScale"),
    highContrast: params.get("accessibilityHighContrast"),
    audioGuide: params.get("audioGuide"),
}), resolveAccessibilitySettings({}));
let epgUserAgent = safeInit("epgUserAgent", () => buildEpgUserAgent({
    override: params.get("epgUserAgent"),
    makerId: params.get("makerId"),
    modelName: params.get("modelName"),
    browserVersion: params.get("browserVersion"),
}), "");
const accessibilityStyle = document.createElement("style");
document.head.append(accessibilityStyle);

function applyReceiverSettings(input: Record<string, unknown>) {
    if (input.captionLanguage != null || input.captionAudioMode != null) {
        captionSettings = resolveCaptionSettings({
            language: input.captionLanguage ?? captionSettings.language,
            audioMode: input.captionAudioMode ?? captionSettings.audioMode,
        });
        safeRun("player.setCaptionSettings", () => player.setCaptionSettings(captionSettings));
    }
    if (input.accessibilityCaptionScale != null
        || input.accessibilityHighContrast != null || input.audioGuide != null) {
        accessibilitySettings = resolveAccessibilitySettings({
            captionScale: input.accessibilityCaptionScale ?? accessibilitySettings.captionScale,
            highContrast: input.accessibilityHighContrast ?? accessibilitySettings.highContrast,
            audioGuide: input.audioGuide ?? accessibilitySettings.audioGuide,
        });
        safeRun("player.setAccessibilitySettings", () => player.setAccessibilitySettings(accessibilitySettings));
        safeRun("accessibilityCss", () => {
            accessibilityStyle.textContent = accessibilityCss(accessibilitySettings);
        });
    }
    if (typeof input.epgUserAgent === "string" && input.epgUserAgent.trim() !== "") {
        epgUserAgent = input.epgUserAgent.trim();
    }
}
safeRun("applyReceiverSettings(initial)", () => applyReceiverSettings({
    captionLanguage: captionSettings.language,
    captionAudioMode: captionSettings.audioMode,
    accessibilityCaptionScale: accessibilitySettings.captionScale,
    accessibilityHighContrast: accessibilitySettings.highContrast,
    audioGuide: accessibilitySettings.audioGuide,
}));
// リモコン
const remoteControl = new StatusBarIndicator(browserElement.querySelector(".remote-control-receiving-status")!, browserElement.querySelector(".remote-control-networking-status")!);

const remoteControlStatusContainer = document.querySelector(".remote-control-status-container") as HTMLElement;
remoteControlStatusContainer.style.visibility = "hidden";

const ccStatus = document.getElementById("cc-status")!;

const ccStatusAnimation: Animation = safeInit("ccStatusAnimation",
    () => ccStatus.animate([{ visibility: "hidden", offset: 1 }], {
        duration: 2000,
        fill: "forwards",
    }),
    { cancel() { }, play() { } } as unknown as Animation);

// チャンネルバナー／番組案内カードのオーバーレイ。
// 選局時や番組表からの案内表示で使う。一定時間で自動的に消える。
const infoOverlay = document.createElement("div");
infoOverlay.className = "arib-info-overlay";
infoOverlay.setAttribute("data-info-overlay", "");
infoOverlay.style.cssText = [
    "position:fixed", "left:4%", "right:4%", "bottom:6%", "z-index:9999",
    "background:rgba(16,20,28,0.88)", "color:#fff", "border-radius:12px",
    "padding:16px 20px", "font-size:28px", "line-height:1.45",
    "display:none", "pointer-events:none", "box-shadow:0 4px 24px rgba(0,0,0,0.5)",
].join(";");
safeRun("infoOverlay append", () => document.body.append(infoOverlay));
let infoOverlayTimer: number | undefined;

function hideInfoOverlay() {
    infoOverlay.style.display = "none";
    infoOverlay.replaceChildren();
    if (infoOverlayTimer != null) {
        window.clearTimeout(infoOverlayTimer);
        infoOverlayTimer = undefined;
    }
}

function showInfoOverlay(build: (root: HTMLElement) => void, timeoutMs: number) {
    hideInfoOverlay();
    safeRun("showInfoOverlay build", () => build(infoOverlay));
    infoOverlay.style.display = "";
    if (accessibilitySettings.audioGuide) {
        safeRun("speakText", () =>
            speakText(convertAribGaiji(infoOverlay.textContent ?? ""), { interrupt: true }));
    }
    infoOverlay.style.pointerEvents = "auto";
    infoOverlayTimer = window.setTimeout(hideInfoOverlay, timeoutMs);
}

function overlayLine(text: string, fontSize: number, bold = false): HTMLElement {
    const div = document.createElement("div");
    div.textContent = text;
    div.style.fontSize = `${fontSize}px`;
    if (bold) {
        div.style.fontWeight = "bold";
    }
    return div;
}

type OverlayLink = { label: string, url: string };

function appendOverlayLinks(root: HTMLElement, links: OverlayLink[] | undefined) {
    for (const link of links ?? []) {
        if (!link.url.startsWith("https://")) {
            continue;
        }
        const anchor = document.createElement("a");
        anchor.textContent = link.label;
        anchor.href = "#";
        anchor.style.cssText = "color:#8ecbff;margin-right:24px;font-size:24px";
        anchor.addEventListener("click", (ev) => {
            ev.preventDefault();
            // ページ遷移ではなくネイティブ側で既定ブラウザを開く
            postMessage({ type: "openLink", url: link.url });
        });
        root.append(anchor);
    }
}

function appendBadges(root: HTMLElement, program: ProgramDetailSummary | undefined) {
    if (!program) {
        return;
    }
    const badges = programBadges(program);
    if (badges.length === 0) {
        return;
    }
    const row = document.createElement("div");
    row.style.cssText = "margin-top:8px";
    for (const badge of badges) {
        const chip = document.createElement("span");
        chip.textContent = badge;
        chip.style.cssText = "display:inline-block;border:1px solid rgba(255,255,255,0.6);"
            + "border-radius:999px;padding:1px 12px;margin-right:8px;font-size:20px";
        row.append(chip);
    }
    root.append(row);
}

function appendLogo(root: HTMLElement, logoDataUrl: string | undefined) {
    if (!logoDataUrl || !logoDataUrl.startsWith("data:image/bmp;base64,")) {
        return;
    }
    const img = document.createElement("img");
    img.src = logoDataUrl;
    img.alt = "";
    // ロゴは16:9で表示すると本来の比率になる
    img.style.cssText = "height:54px;width:96px;object-fit:contain;vertical-align:middle;margin-right:16px";
    root.prepend(img);
}

const epg: EPG = {
    tune(originalNetworkId, transportStreamId, serviceId) {
        console.error("tune", originalNetworkId, transportStreamId, serviceId);
        postMessage({
            type: "tune",
            originalNetworkId,
            transportStreamId,
            serviceId,
        });
        return true;
    }
};

let reservationCache: Reservation[] | null = null;
function loadReservations(): Reservation[] {
    return reservationCache ?? [];
}
function saveReservations(list: Reservation[]) {
    reservationCache = normalizeReservations(list);
    postMessage({ type: "reservationReplace", reservations: reservationCache } as any);
}
function reservationDefaults() {
    return {
        originalNetworkId: currentServiceIds.originalNetworkId ?? networkId ?? undefined,
        transportStreamId: currentServiceIds.transportStreamId ?? undefined,
        serviceId: currentServiceIds.serviceId ?? serviceId ?? undefined,
        eventId: null,
        seriesId: null,
    };
}
function buildBmlReservation(kind: "tune" | "record", ref: any, startTime?: any, expireTime?: any) {
    return makeReservation(kind, ref, reservationDefaults(), startTime, undefined, expireTime);
}
Object.assign(epg as any, {
    resolveEventReference(ref: any) {
        return parseEventReference(ref, reservationDefaults());
    },
    isScheduledToTune(ref: any, startTime?: any) {
        const r = buildBmlReservation("tune", ref, startTime);
        return r != null && loadReservations().some(x => sameReservationTarget(x, r));
    },
    scheduleToTune(ref: any, startTime?: any) {
        const r = buildBmlReservation("tune", ref, startTime);
        if (r == null) return false;
        saveReservations(upsertReservation(loadReservations(), r));
        return true;
    },
    unscheduleToTune(ref: any) {
        const r = buildBmlReservation("tune", ref);
        if (r == null) return false;
        saveReservations(removeReservation(loadReservations(), r));
        return true;
    },
    isScheduledToRecord(ref: any, startTime?: any) {
        const r = buildBmlReservation("record", ref, startTime);
        return r != null && loadReservations().some(x => sameReservationTarget(x, r));
    },
    scheduleToRecord(ref: any, startTime?: any) {
        const r = buildBmlReservation("record", ref, startTime);
        if (r == null) return false;
        saveReservations(upsertReservation(loadReservations(), r));
        return true;
    },
    unscheduleToRecord(ref: any) {
        const r = buildBmlReservation("record", ref);
        if (r == null) return false;
        saveReservations(removeReservation(loadReservations(), r));
        return true;
    },
});

let networkEnabled = false;
let isRecord = false;

const apiIP: IP = {
    getConnectionType() {
        return 403;
    },
    isIPConnected() {
        const result = (networkEnabled && !isRecord) ? 1 : 0;
        diagLog("isIPConnected", `result=${result} networkEnabled=${networkEnabled} isRecord=${isRecord}`);
        return result;
    },
    async transmitTextDataOverIP(uri, body) {
        if (!(networkEnabled && !isRecord)) {
            return { resultCode: NaN, statusCode: "", response: new Uint8Array() };
        }
        try {
            const res = await window.fetch("https://tvtdatabroadcastinghybrid-api.invalid/api/post/" + uri, {
                method: "POST",
                headers: {
                    "Content-Type": "application/x-www-form-urlencoded"
                },
                body,
            });
            return { resultCode: 1, statusCode: res.status.toString(), response: new Uint8Array(await res.arrayBuffer()) };
        } catch {
            return { resultCode: NaN, statusCode: "", response: new Uint8Array() };
        }
    },
    async get(uri) {
        if (!(networkEnabled && !isRecord)) {
            return {};
        }
        try {
            const res = await window.fetch("https://tvtdatabroadcastinghybrid-api.invalid/api/get/" + uri, {
                method: "GET",
            });
            return { statusCode: res.status, headers: res.headers, response: new Uint8Array(await res.arrayBuffer()) };
        } catch {
            return {};
        }
    },
    // 以前は未実装で、web-bml側がnullを返し「接続なし」と判定され得た。
    // プロキシ経由で宛先へ実際にHTTP取得を試み、応答があれば到達可能とする。
    async confirmIPNetwork(destination, isICMP, timeoutMillis) {
        const started = Date.now();
        if (!(networkEnabled && !isRecord)) {
            diagLog("confirmIPNetwork", `blocked networkEnabled=${networkEnabled} isRecord=${isRecord} destination=${diagStripUrl(destination)}`);
            return { success: false, ipAddress: null, responseTimeMillis: null };
        }
        const target = /^https?:\/\//i.test(destination) ? destination : `https://${destination}/`;
        const controller = new AbortController();
        const timer = setTimeout(() => controller.abort(), Math.max(1000, timeoutMillis || 4000));
        try {
            const res = await window.fetch("https://tvtdatabroadcastinghybrid-api.invalid/api/get/" + target, {
                method: "GET",
                signal: controller.signal,
            });
            const elapsed = Date.now() - started;
            diagLog("confirmIPNetwork", `success status=${res.status} isICMP=${isICMP} elapsedMs=${elapsed} destination=${diagStripUrl(destination)}`);
            return { success: true, ipAddress: null, responseTimeMillis: elapsed };
        } catch (e) {
            diagLog("confirmIPNetwork", `failed ${String(e)} isICMP=${isICMP} destination=${diagStripUrl(destination)}`);
            return { success: false, ipAddress: null, responseTimeMillis: null };
        } finally {
            clearTimeout(timer);
        }
    },
};

const gainNode: GainNode = safeInit("AudioContext", () => {
    const audioContext = new AudioContext();
    const node = audioContext.createGain();
    node.connect(audioContext.destination);
    return node;
}, { gain: { value: 1 }, connect() { } } as unknown as GainNode);

safeRun("player.setPRAAudioNode", () => player.setPRAAudioNode(gainNode));

let changeCallback: ((value: string) => void) | undefined;

const inputApplication: InputApplication = {
    launch(opts) {
        if (changeCallback != null) {
            this.cancel("other");
        }
        postMessage({
            type: "input",
            characterType: opts.characterType,
            maxLength: opts.maxLength,
            value: opts.value,
            allowedCharacters: opts.allowedCharacters,
            inputMode: opts.inputMode,
            multiline: opts.multiline,
        });
        changeCallback = opts.callback;
    },
    cancel(reason) {
        if (changeCallback != null) {
            changeCallback = undefined;
            postMessage({
                type: "cancelInput",
                reason,
            });
        }
    },
};

function X_DPA_startResidentApp(appName: string, showAV: number, returnURI: string, Ex_info: string[]): number {
    if (appName === "ComBrowser") {
        const uri = Ex_info[0];
        const mode = Ex_info[1];
        const fullscreen = Ex_info[2] === "1";
        if (!uri.startsWith("http://") && !uri.startsWith("https://")) {
            return NaN;
        }
        if (mode === "0") {
            // 0: 本規定に準じたコンテンツを表示可能なブラウザ
            // 非リンクコンテンツへと遷移 (TR-B14 第三分冊 図8-9)
            return NaN;
        }
        // 1: 通信事業者仕様ブラウザ
        // 2: HTMLブラウザ
        // fullscreenが1ならば原則としてデータ放送ブラウザの表示を終了する
        postMessage({
            type: "startBrowser",
            uri,
            fullscreen,
        });
        // データ放送ブラウザは，当該拡張関数を実行後，引き続きスクリプトの実行を継続することが望ましい
        // TR-B14 第三分冊 7.10.8
        return 1;
    } else if (appName === "BookmarkList") {
        return NaN;
    }
    return NaN;
}

// Hybridcast (放送通信連携HTML5) 設定 nativeからhtml5Configで設定される
let html5Enabled = false;
let html5AutoStartBroadcastAIT = true;
let residentAppVersion: { [appName: string]: any[] } = {};
// nativeが挿入中のB-CASカードから読み取ったカードID (16進12桁)
let cardIdHex: string | null = null;
let deviceIdentifiers: { [type: string]: string } = {};
let browserVersion = "1.0";
let eventMask = 0xffff;

let currentServiceIds: { originalNetworkId?: number, transportStreamId?: number, serviceId?: number } = {};

function aitToMessage(app: Html5Application, ait: Html5AIT) {
    return {
        profile: "hybridcast",
        ...currentServiceIds,
        url: app.url!,
        organizationId: app.organizationId,
        applicationId: app.applicationId,
        controlCode: app.controlCode,
        applicationType: app.applicationType,
        priority: app.priority,
        boundaries: app.boundaries,
        aitSource: ait.source,
        applications: ait.applications,
    };
}

const aitHost = new AITControlledAppHost({
    async fetchXMLAIT(uri) {
        if (!(networkEnabled && !isRecord && html5Enabled)) {
            diagLog("ait", `fetchXMLAIT blocked networkEnabled=${networkEnabled} isRecord=${isRecord} html5Enabled=${html5Enabled} uri=${diagStripUrl(uri)}`);
            return null;
        }
        diagLog("ait", `fetchXMLAIT start uri=${diagStripUrl(uri)}`);
        try {
            const res = await window.fetch("https://tvtdatabroadcastinghybrid-api.invalid/api/get/" + uri, { method: "GET" });
            diagLog("ait", `fetchXMLAIT status=${res.status} uri=${diagStripUrl(uri)}`);
            if (!res.ok) {
                return null;
            }
            return await res.text();
        } catch (e) {
            diagLog("ait", `fetchXMLAIT error ${String(e)} uri=${diagStripUrl(uri)}`);
            return null;
        }
    },
    launch(app, ait) {
        diagLog("ait", `launch requested html5Enabled=${html5Enabled} networkEnabled=${networkEnabled} isRecord=${isRecord} url=${diagStripUrl(app.url ?? "")} controlCode=${app.controlCode} applicationType=${app.applicationType}`);
        if (!html5Enabled) {
            return false;
        }
        console.log("launchHtml5", app, ait);
        postMessage({
            type: "launchHtml5",
            autoStart: false,
            ...aitToMessage(app, ait),
        });
        return true;
    },
    supportedApplicationTypes: new Set([0x0010, 0x0011]),
    log: (...args) => console.log(...args),
});

// 放送で伝送されるAITのAUTOSTART/KILL処理 (STD-B24 第四編)
let broadcastAutoStarted: string | null = null;
let broadcastAutoStartedUrl: string | null = null;
// 手動終了したアプリは、AITから消えるかURLが変わるまで再起動しない
const broadcastSuppressed = new Set<string>();
let broadcastGeneration = 0;
function processBroadcastAIT() {
    const ait = aitHost.getBroadcastAIT();
    if (!html5Enabled) {
        return;
    }
    if (ait == null) {
        if (broadcastAutoStarted != null) {
            broadcastAutoStarted = null;
            broadcastAutoStartedUrl = null;
            broadcastGeneration++;
            postMessage({ type: "killHtml5", reason: "ait-gone" });
        }
        broadcastSuppressed.clear();
        return;
    }
    const running = broadcastAutoStarted;
    if (running != null) {
        const app = ait.applications.find(x => `${x.organizationId}.${x.applicationId}` === running);
        if (app == null || app.controlCode === 0x03 || app.controlCode === 0x04 || app.controlCode === 0x07) {
            // DESTROY/KILL/DISABLED/消滅で終了
            broadcastAutoStarted = null;
            broadcastAutoStartedUrl = null;
            broadcastGeneration++;
            postMessage({ type: "killHtml5", reason: "ait" });
            return;
        }
        if (app.controlCode === 0x02) {
            // PRESENTへの変化では自動起動を維持しない
            broadcastAutoStarted = null;
            broadcastAutoStartedUrl = null;
            broadcastGeneration++;
            postMessage({ type: "killHtml5", reason: "ait-present" });
            return;
        }
        if (app.url != null && broadcastAutoStartedUrl != null && app.url !== broadcastAutoStartedUrl) {
            // URL変更は新世代として起動し直す
            broadcastAutoStartedUrl = app.url;
            const generation = ++broadcastGeneration;
            queueMicrotask(() => {
                if (generation === broadcastGeneration && broadcastAutoStarted === running) {
                    postMessage({ type: "launchHtml5", autoStart: true, ...aitToMessage(app, ait) });
                }
            });
        }
        return;
    }
    if (!html5AutoStartBroadcastAIT || !(networkEnabled && !isRecord)) {
        diagLog("ait", `broadcast AUTOSTART skipped autoStart=${html5AutoStartBroadcastAIT} networkEnabled=${networkEnabled} isRecord=${isRecord} applications=${ait.applications.length}`);
        return;
    }
    const autostart = ait.applications
        .filter(x => x.controlCode === 0x01 && x.url != null && (x.applicationType === 0x0010 || x.applicationType === 0x0011))
        .filter(x => !broadcastSuppressed.has(`${x.organizationId}.${x.applicationId}:${x.url}`))
        .sort((a, b) => b.priority - a.priority)[0];
    if (autostart != null) {
        broadcastAutoStarted = `${autostart.organizationId}.${autostart.applicationId}`;
        broadcastAutoStartedUrl = autostart.url;
        const generation = ++broadcastGeneration;
        queueMicrotask(() => {
            if (generation === broadcastGeneration && broadcastAutoStarted != null) {
                postMessage({ type: "launchHtml5", autoStart: true, ...aitToMessage(autostart, ait) });
            }
        });
    }
}
// nativeから手動終了が通知されたら再起動を抑止する
function suppressBroadcastAutoStart() {
    if (broadcastAutoStarted != null) {
        broadcastSuppressed.add(`${broadcastAutoStarted}:${broadcastAutoStartedUrl ?? ""}`);
        broadcastAutoStarted = null;
        broadcastAutoStartedUrl = null;
        broadcastGeneration++;
    }
}

const bmlBrowser = new BMLBrowser({
    containerElement: contentElement,
    mediaElement: videoContainer,
    indicator: remoteControl,
    fonts: {
        roundGothic,
        boldRoundGothic,
        squareGothic
    },
    epg,
    videoPlaneModeEnabled: true,
    audioNodeProvider: {
        getAudioDestinationNode() {
            return gainNode;
        }
    },
    ip: apiIP,
    inputApplication,
    greg: {
        getReg(index) {
            return window.sessionStorage.getItem(`bml-greg:${index}`) ?? "";
        },
        setReg(index, value) {
            window.sessionStorage.setItem(`bml-greg:${index}`, value);
        },
    },
    setMainAudioStreamCallback(componentId, channelId) {
        const index = audioESList.findIndex(x => x.componentId === componentId);
        const es = audioESList[index];
        if (es == null) {
            return false;
        }
        postMessage({
            type: "changeMainAudioStream",
            componentId,
            index,
            pid: es.pid,
            channelId,
        });
        return true;
    },
    X_DPA_startResidentApp,
    extension: {
        getBrowserSupport(sProvider, functionname, additionalinfoList) {
            if (sProvider !== "ARIB" || !html5Enabled) {
                return undefined;
            }
            const [a1, a2] = additionalinfoList;
            // IPTVFJ STD-0013 6.1.5 / TR-B14 第三編 第2部 8.8.1(1)
            if (functionname === "APIGroup" && a1 === "AITControlledApp.Start") {
                return 1;
            }
            if (functionname === "AITControlledAppEngineFunction") {
                return a1 === "IPTV-F" && a2 === "HTML5_ph0" ? 1 : 0;
            }
            if (functionname === "AITTransferMethod" || functionname === "AITTransportMethod") {
                return a1 === "XML" && a2 === "HTTP" ? 1 : 0;
            }
            return undefined;
        },
        getResidentAppVersion(appName) {
            if (!html5Enabled) {
                return null;
            }
            return residentAppVersion[appName] ?? null;
        },
        getIRDID(type) {
            // 種別はCA_system_id。nativeが実カードから読んだ値を種別ごとに返す
            return deviceIdentifiers[String(type)] ?? (type === 5 ? cardIdHex : null);
        },
        aitControlledApp: aitHost,
    },
});

function isFullScreenVideo(): boolean {
    return videoContainer.clientWidth === browserElement.clientWidth && videoContainer.clientHeight === browserElement.clientHeight;
}

// trueであればデータ放送の上に動画を表示させる非表示状態
bmlBrowser.addEventListener("invisible", (evt) => {
    console.log("invisible", evt.detail);
    if (evt.detail) {
        contentElement.style.clipPath = "inset(0px)";
    } else {
        contentElement.style.clipPath = "";
    }
    postMessage({
        type: "invisible",
        invisible: evt.detail || isFullScreenVideo(),
    });
});

bmlBrowser.addEventListener("load", (evt) => {
    console.log("load", evt.detail);
    const width = evt.detail.resolution.width + "px";
    const aspectNum = evt.detail.displayAspectRatio.numerator;
    const aspectDen = evt.detail.displayAspectRatio.denominator;
    const scaleY = (evt.detail.resolution.width / evt.detail.resolution.height) / (aspectNum / aspectDen);
    const transform = `scaleY(${scaleY})`;
    const height = (evt.detail.resolution.height * scaleY) + "px";
    if (browserElement.style.width !== width || browserElement.style.height !== height || contentElement.style.transform !== transform) {
        browserElement.style.width = width;
        browserElement.style.height = height;
        contentElement.style.transform = transform;
        ccContainer.style.width = width;
        ccContainer.style.height = height;
        onResized();
    }
});

type FromWebViewMessage = {
    type: "videoChanged",
    left: number,
    top: number,
    right: number,
    bottom: number,
    invisible: boolean,
} | {
    type: "status",
    url: string,
    receiving: boolean,
    loading: boolean,
} | {
    type: "invisible",
    invisible: boolean,
} | {
    type: "tune",
    originalNetworkId: number,
    transportStreamId: number,
    serviceId: number,
} | {
    type: "nvramRead",
    filename: string,
    structure: string,
    data: any[] | null,
} | {
    type: "usedKeyList",
    usedKeyList: { [key: string]: boolean },
} | {
    type: "cancelInput",
    reason: InputCancelReason,
} | {
    type: "input",
    characterType: InputCharacterType,
    allowedCharacters?: string,
    maxLength: number,
    value: string,
    inputMode: "text" | "password",
    multiline: boolean,
} | {
    type: "changeAudioStream",
    componentId: number,
    pid: number,
    // -1
    index: number,
    channelId?: number,
} | {
    type: "changeMainAudioStream",
    componentId: number,
    pid: number,
    index: number,
    channelId?: number,
} | {
    type: "serviceInfo",
    networkId: number,
    serviceId: number,
    cProfile: boolean,
} | {
    type: "startBrowser",
    uri: string,
    fullscreen: boolean,
} | ({
    type: "launchHtml5",
    autoStart: boolean,
} & ReturnType<typeof aitToMessage>) | {
    type: "killHtml5",
    reason: string,
} | {
    type: "html5Data",
    data: any,
} | {
    type: "rpcResult",
    result: any,
} | {
    // 案内カードの配信リンクを既定ブラウザで開く
    type: "openLink",
    url: string,
};

bmlBrowser.addEventListener("videochanged", (evt) => {
    const { left, top, right, bottom } = evt.detail.boundingRect;
    postMessage({
        type: "videoChanged",
        left: left * window.devicePixelRatio,
        top: top * window.devicePixelRatio,
        right: right * window.devicePixelRatio,
        bottom: bottom * window.devicePixelRatio,
        invisible: (bmlBrowser.content.invisible ?? true) || isFullScreenVideo(),
    });
});

bmlBrowser.addEventListener("usedkeylistchanged", (evt) => {
    const { usedKeyList } = evt.detail;
    postMessage({
        type: "usedKeyList",
        usedKeyList: Object.fromEntries([...usedKeyList.values()].map(x => [x, true])),
    });
});

bmlBrowser.addEventListener("audiostreamchanged", (evt) => {
    const { componentId, channelId } = evt.detail;
    const index = audioESList.findIndex(x => x.componentId === componentId);
    postMessage({
        type: "changeAudioStream",
        componentId,
        index,
        pid: audioESList[index]?.pid,
        channelId,
    });
});

let pcr: number | undefined;
let currentTimeCounter = 0;
let lastEIT: any = null;

// LibISDB/Filters/AnalyzerFilter.cppを参照
const audioStreamType = new Set([
    0x03,
    0x04,
    0x0f,
    0x11,
    0x81,
    0x82,
    0x83,
    0x87,
]);

let audioESList: ComponentPMT[] = [];

let pmtRetrieved = false;
// ワンセグのデータ放送の場合dボタンを押すまで起動しない状態にしておく
let cProfile = false;
let oneSegLaunched = false;

function onMessage(msg: ResponseMessage) {
    if (msg.type === "pes") {
        player.push(msg.streamId, Uint8Array.from(msg.data), msg.pts);
    } else if (msg.type === "pcr") {
        pcr = (msg.pcrBase + msg.pcrExtension / 300) / 90;
    } else if (msg.type === "pmt") {
        audioESList = msg.components.filter(x => audioStreamType.has(x.streamType)).sort((a, b) => a.componentId - b.componentId);
        if (!pmtRetrieved) {
            // 地上デジタル放送向けマルチメディア符号化方式(Cプロファイル) 0x000d
            cProfile = msg.components.some(x => x.dataComponentId === 0x000d);
            if (cProfile) {
                // loadが呼ばれる前はまだ960pxが設定されていてデータ取得中の表示が小さくなってしまうので変えておく
                browserElement.style.width = "240px";
                browserElement.style.height = "480px";
                onResized();
                if (!oneSegLaunched) {
                    browserElement.style.visibility = "hidden";
                }
                remoteControlStatusContainer.style.visibility = "visible";
            }
            postMessage({
                type: "serviceInfo",
                networkId,
                serviceId,
                cProfile,
            });
        }
        pmtRetrieved = true;
    } else if (msg.type === "currentTime") {
        isRecord = new Date().getTime() - msg.timeUnixMillis >= 5 * 60 * 1000;
    } else if (msg.type === "eitPresentFollowing") {
        lastEIT = msg;
    } else if (msg.type === "programInfo") {
        if (msg.originalNetworkId != null && msg.transportStreamId != null && msg.serviceId != null) {
            currentServiceIds = { originalNetworkId: msg.originalNetworkId, transportStreamId: msg.transportStreamId, serviceId: msg.serviceId };
        }
    } else if (msg.type === "ait") {
        aitHost.setBroadcastAIT(msg.section);
        processBroadcastAIT();
    }
    // HTML5アプリケーションエンジン向けに中継する
    const eventAllowed = msg.type !== "esEventUpdated" || (eventMask & 0x0004) !== 0;
    if (eventAllowed && html5Enabled && (msg.type === "eitPresentFollowing" || msg.type === "programInfo" || msg.type === "esEventUpdated" || msg.type === "ait" || msg.type === "pmt" || (msg.type === "currentTime" && ++currentTimeCounter % 10 === 0))) {
        postMessage({ type: "html5Data", data: msg });
    }
    bmlBrowser.emitMessage(msg);
}

const tsStream = decodeTS({
    sendCallback: onMessage,
    serviceId,
    parsePES: true,
});

type ToWebViewMessage = {
    type: "stream",
    data: number[],
    time?: number,
} | {
    type: "streamBase64",
    data: string,
    time?: number,
} | {
    type: "key",
    keyCode: number,
} | {
    type: "caption",
    enable: boolean,
    showIndicator: boolean,
    captionLanguage?: string,
    captionAudioMode?: string,
    audioGuide?: boolean,
    accessibilityCaptionScale?: number,
    accessibilityHighContrast?: boolean,
} | {
    type: "nvramRead",
    filename: string,
    structure: string,
} | {
    type: "nvramWrite",
    filename: string,
    structure: string,
    data: any[],
} | {
    type: "volume",
    value: number,
} | {
    type: "nvramDelete",
} | {
    type: "enableNetwork",
    enable: boolean,
} | {
    type: "changeInput",
    value: string,
} | {
    type: "cancelInput",
} | {
    type: "mainAudioStreamChanged",
    pid?: number,
    index: number,
    componentId?: number,
    channelId: number,
} | {
    type: "launchOneSeg",
} | {
    // 選局時のチャンネルバナー
    type: "channelBanner",
    serviceName: string,
    channelName?: string,
    title?: string,
    genreName?: string,
    genreColor?: string,
    timeRange?: string,
    progressPercent?: number,
    signalLabel?: string,
    program?: ProgramDetailSummary,
    logoDataUrl?: string,
    timeoutMs?: number,
} | {
    // 番組表からの案内カード（データ放送の案内表示に相当）
    type: "programCard",
    serviceName: string,
    title: string,
    text?: string,
    genreName?: string,
    genreColor?: string,
    timeRange?: string,
    note?: string,
    links?: OverlayLink[],
    program?: ProgramDetailSummary,
    logoDataUrl?: string,
    recommendations?: { title?: string, timeRange?: string }[],
    timeoutMs?: number,
} | {
    // おすすめ・履歴・予約・録画の一覧表示
    type: "infoList",
    title: string,
    lines?: string[],
    timeoutMs?: number,
} | {
    type: "hideInfoOverlay",
} | {
    // nativeが挿入中のB-CASカードから読み取ったカードID (16進12桁) またはnull
    type: "irdid",
    value: string | null,
} | {
    type: "html5Config",
    enabled: boolean,
    autoStartBroadcastAIT: boolean,
    residentAppVersion: { [appName: string]: any[] },
    browserVersion?: string,
    eventMask?: number,
    reservations?: Reservation[],
    deviceIdentifiers?: { [type: string]: string },
    fontAssignmentMode?: string,
    captionLanguage?: string,
    captionAudioMode?: string,
    audioGuide?: boolean,
    accessibilityCaptionScale?: number,
    accessibilityHighContrast?: boolean,
    epgUserAgent?: string,
    reservationFollowChanges?: boolean,
    programs?: FollowableProgram[],
} | {
    // SDTT告知。sectionはセクションのバイト列 (数値配列)。
    type: "sdttNotice",
    section?: number[],
    enabled?: boolean,
    timeoutMs?: number,
} | {
    type: "html5Stopped",
} | {
    type: "bmlVisibility",
    visible: boolean,
} | {
    // HTML5アプリケーションからのreplaceApplication
    type: "html5Replace",
    organizationId: number,
    applicationId: number,
    aitUrl: string | null,
} | {
    // HTML5エンジンからの同期呼び出し
    type: "rpc",
    method: string,
    params: any,
};

// 1分間無操作であればデータ取得中の表示を消す
let remoteControlStatusTimeoutMillis = 60 * 1000;
let remoteControlStatusTimeout = Number.MAX_VALUE;

function fromBase64(input: string): Uint8Array<ArrayBuffer> {
    if ("fromBase64" in globalThis.Uint8Array) {
        return Uint8Array.fromBase64(input);
    } else {
        return Uint8Array.from(window.atob(input), c => c.charCodeAt(0));
    }
}

const sdttDeduper = new SdttNoticeDeduper();

function onWebViewMessage(data: ToWebViewMessage, reply: (data: FromWebViewMessage) => void) {
    if (!cProfile && data.type !== "key" && performance.now() >= remoteControlStatusTimeout) {
        remoteControlStatusContainer.style.visibility = "hidden";
        remoteControlStatusTimeout = Number.MAX_VALUE;
    }
    if (data.type === "stream") {
        if (!oneSegLaunched && cProfile) {
            return;
        }
        const ts = data.data;
        const prevPCR = pcr;
        tsStream.push(Uint8Array.from(ts));
        const curPCR = pcr;
        if (prevPCR !== curPCR && curPCR != null) {
            safeRun("player.updateTime", () => player.updateTime(curPCR - 450));
        }
    } else if (data.type === "streamBase64") {
        if (!oneSegLaunched && cProfile) {
            return;
        }
        const ts = data.data;
        const prevPCR = pcr;
        tsStream.push(fromBase64(ts));
        const curPCR = pcr;
        if (prevPCR !== curPCR && curPCR != null) {
            safeRun("player.updateTime", () => player.updateTime(curPCR - 450));
        }
    } else if (data.type === "key") {
        safeRun("hideInfoOverlay", hideInfoOverlay);
        remoteControlStatusContainer.style.visibility = "visible";
        try {
            bmlBrowser.content.processKeyDown(data.keyCode);
        } finally {
            // keyDownで例外が出てもkeyUpは必ず送る
            safeRun("processKeyUp", () => bmlBrowser.content.processKeyUp(data.keyCode));
        }
        remoteControlStatusTimeout = performance.now() + remoteControlStatusTimeoutMillis;
    } else if (data.type === "caption") {
        safeRun("applyReceiverSettings(caption)", () =>
            applyReceiverSettings(data as Record<string, unknown>));
        if (data.enable) {
            if (data.showIndicator) {
                ccStatus.style.display = "";
                ccStatus.textContent = "字幕オン";
                ccStatusAnimation.cancel();
                ccStatusAnimation.play();
            }
            player.showCC();
        } else {
            if (data.showIndicator) {
                ccStatus.style.display = "";
                ccStatus.textContent = "字幕オフ";
                ccStatusAnimation.cancel();
                ccStatusAnimation.play();
            }
            player.hideCC();
        }
    } else if (data.type === "nvramRead") {
        reply({
            type: "nvramRead",
            filename: data.filename,
            structure: data.structure,
            data: bmlBrowser.nvram.readPersistentArray(data.filename, data.structure),
        });
    } else if (data.type === "nvramWrite") {
        bmlBrowser.nvram.writePersistentArray(data.filename, data.structure, data.data, undefined, true);
    } else if (data.type === "volume") {
        gainNode.gain.value = data.value;
    } else if (data.type === "nvramDelete") {
        const keys: string[] = [];
        for (let i = 0; i < window.localStorage.length; i++) {
            const key = window.localStorage.key(i);
            if (key != null && key.startsWith("nvram_")) {
                keys.push(key);
            }
        }
        for (const key of keys) {
            window.localStorage.removeItem(key);
        }
    } else if (data.type === "enableNetwork") {
        networkEnabled = data.enable;
        diagLog("network", `enableNetwork=${networkEnabled} isRecord=${isRecord}`);
    } else if (data.type === "changeInput") {
        changeCallback?.(data.value);
        changeCallback = undefined;
    } else if (data.type === "cancelInput") {
        changeCallback = undefined;
    } else if (data.type === "mainAudioStreamChanged") {
        if (data.componentId != null) {
            bmlBrowser.setMainAudioStream(data.componentId, data.channelId);
        } else {
            const index = data.pid != null ? audioESList.findIndex(x => x.pid === data.pid) : data.index;
            const es = audioESList[index];
            if (es != null) {
                bmlBrowser.setMainAudioStream(es.componentId, data.channelId);
            }
        }
    } else if (data.type === "irdid") {
        cardIdHex = data.value;
    } else if (data.type === "html5Config") {
        html5Enabled = data.enabled;
        diagLog("html5", `html5Config enabled=${html5Enabled} autoStartBroadcastAIT=${data.autoStartBroadcastAIT}`);
        html5AutoStartBroadcastAIT = data.autoStartBroadcastAIT;
        residentAppVersion = data.residentAppVersion ?? {};
        browserVersion = data.browserVersion ?? browserVersion;
        eventMask = data.eventMask ?? eventMask;
        if (data.reservations != null) {
            reservationCache = normalizeReservations(data.reservations);
        }
        if (data.deviceIdentifiers != null) {
            deviceIdentifiers = data.deviceIdentifiers;
        }
        safeRun("applyReceiverSettings(html5Config)", () =>
            applyReceiverSettings(data as Record<string, unknown>));
        safeRun("followReservationChanges", () => {
            if (data.programs != null && data.reservationFollowChanges !== false) {
                const followed = followReservationChanges(loadReservations(), data.programs, {
                    nowMs: Date.now(),
                });
                if (followed.changed) {
                    saveReservations(followed.reservations);
                }
            }
        });
        // 設定が後から来た場合もAUTOSTART判定をやり直す
        safeRun("processBroadcastAIT", processBroadcastAIT);
    } else if (data.type === "html5Stopped") {
        // 手動終了: 同じAIT/URLでは自動再起動しない
        suppressBroadcastAutoStart();
    } else if (data.type === "bmlVisibility") {
        // 子要素のvisibilityで打ち消されないようにopacityで隠す
        browserElement.style.opacity = data.visible ? "" : "0";
        ccContainer.style.opacity = data.visible ? "" : "0";
    } else if (data.type === "html5Replace") {
        const org = data.organizationId.toString(16);
        const app = data.applicationId.toString(16);
        let result: number;
        if (data.aitUrl == null) {
            result = aitHost.startAITControlledApp(org, app, undefined, null);
        } else {
            aitHost.startReceivingAIT(data.aitUrl, null);
            result = aitHost.startAITControlledApp(org, app, data.aitUrl, null);
        }
        if (Number.isNaN(result)) {
            // 遷移が不可能な場合はdestroyApplicationと同様に再選局と同等の動作を行う
            postMessage({ type: "killHtml5", reason: "replace" });
        }
    } else if (data.type === "rpc") {
        reply({ type: "rpcResult", result: handleRPC(data.method, data.params) });
    } else if (data.type === "channelBanner") {
        showInfoOverlay((root) => {
            const head = overlayLine(
                [data.serviceName, data.channelName].filter((x) => x).join("  "),
                30, true,
            );
            appendLogo(head, data.logoDataUrl);
            root.append(head);
            if (data.title) {
                root.append(overlayLine(data.title, 34, true));
            }
            const meta = [data.timeRange, data.genreName, data.signalLabel ? `信号: ${data.signalLabel}` : ""]
                .filter((x) => x).join("  ");
            if (meta) {
                const metaLine = overlayLine(meta, 24);
                if (data.genreColor) {
                    metaLine.style.borderLeft = `8px solid ${data.genreColor}`;
                    metaLine.style.paddingLeft = "12px";
                }
                root.append(metaLine);
            }
            if (data.progressPercent != null) {
                const barOuter = document.createElement("div");
                barOuter.style.cssText = "height:8px;background:rgba(255,255,255,0.25);border-radius:4px;margin-top:10px";
                const barInner = document.createElement("div");
                const pct = Math.max(0, Math.min(100, data.progressPercent));
                barInner.style.cssText = `height:100%;width:${pct}%;background:#8ecbff;border-radius:4px`;
                barOuter.append(barInner);
                root.append(barOuter);
            }
            appendBadges(root, data.program);
        }, data.timeoutMs ?? 5000);
    } else if (data.type === "programCard") {
        showInfoOverlay((root) => {
            const serviceLine = overlayLine(data.serviceName, 26, true);
            appendLogo(serviceLine, data.logoDataUrl);
            root.append(serviceLine);
            root.append(overlayLine(data.title, 36, true));
            const meta = [data.timeRange, data.genreName].filter((x) => x).join("  ");
            if (meta) {
                const metaLine = overlayLine(meta, 24);
                if (data.genreColor) {
                    metaLine.style.borderLeft = `8px solid ${data.genreColor}`;
                    metaLine.style.paddingLeft = "12px";
                }
                root.append(metaLine);
            }
            appendBadges(root, data.program);
            if (data.text) {
                root.append(overlayLine(data.text.slice(0, 300), 24));
            }
            const cast = extractCastNames(data.program?.extendedText);
            if (cast.length > 0) {
                root.append(overlayLine(`出演: ${cast.join("、")}`, 22));
            }
            const related = (data.recommendations ?? [])
                .filter((r) => r.title && r.title !== data.title)
                .slice(0, 3);
            if (related.length > 0) {
                root.append(overlayLine(
                    "おすすめ: " + related.map((r) => `${r.timeRange ?? ""} ${r.title}`).join(" / "),
                    22));
            }
            if (data.note) {
                root.append(overlayLine(data.note, 22));
            }
            appendOverlayLinks(root, data.links);
        }, data.timeoutMs ?? 15000);
    } else if (data.type === "infoList") {
        showInfoOverlay((root) => {
            root.append(overlayLine(data.title, 30, true));
            for (const line of (data.lines ?? []).slice(0, 15)) {
                root.append(overlayLine(line, 24));
            }
        }, data.timeoutMs ?? 15000);
    } else if (data.type === "sdttNotice") {
        if (data.enabled !== false && data.section != null) {
            const notice = parseSdttSection(data.section);
            if (notice != null && sdttDeduper.shouldNotify(notice)) {
                showInfoOverlay((root) => {
                    root.append(overlayLine("ダウンロード告知を受信しました", 30, true));
                    root.append(overlayLine(
                        notice.updateKind === "common"
                            ? "全受信機共通データの更新です"
                            : "受信機ソフトウェア等の更新です",
                        24));
                }, data.timeoutMs ?? 10000);
            }
        }
    } else if (data.type === "hideInfoOverlay") {
        hideInfoOverlay();
    } else if (data.type === "launchOneSeg") {
        oneSegLaunched = true;
        browserElement.style.visibility = "visible";
    }
}

// HTML5アプリケーションエンジン (navigator.bmlCompat.browserPseudoなど) からの同期呼び出し
function handleRPC(method: string, params: any): any {
    switch (method) {
        case "readPersistentArray":
            return bmlBrowser.nvram.readPersistentArray(params.filename, params.structure);
        case "writePersistentArray":
            return bmlBrowser.nvram.writePersistentArray(params.filename, params.structure, params.data, undefined, true);
        case "getGreg":
            return Array.from({ length: 64 }, (_, i) => window.sessionStorage.getItem(`bml-greg:${i}`) ?? "");
        case "setGreg":
            window.sessionStorage.setItem(`bml-greg:${params.index}`, String(params.value));
            return true;
        case "getCurrentEvent":
            return lastEIT;
        case "getBroadcastAIT":
            return aitHost.getBroadcastAIT();
        case "getBrowserVersion":
            return browserVersion;
        case "getEventMask":
            return eventMask;
        case "reservationList":
            return loadReservations();
        case "getReceiverSettings":
            return {
                fontAssignmentMode,
                captionLanguage: captionSettings.language,
                captionAudioMode: captionSettings.audioMode,
                audioGuide: accessibilitySettings.audioGuide,
                accessibilityCaptionScale: accessibilitySettings.captionScale,
                accessibilityHighContrast: accessibilitySettings.highContrast,
                epgUserAgent,
            };
        case "reservationReplace":
            saveReservations(normalizeReservations(params.reservations));
            return loadReservations();
    }
    return null;
}

// 初期化完了。溜まったメッセージを順に処理する
webViewMessageHandler = onWebViewMessage;
for (const pending of pendingWebViewMessages.splice(0)) {
    dispatchWebViewMessage(pending, window.chrome.webview.postMessage);
}

window.sendMessage = (data: ToWebViewMessage): FromWebViewMessage | null => {
    let result: FromWebViewMessage | null = null;
    try {
        onWebViewMessage(data, (data) => result = data);
    } catch (e) {
        console.error("sendMessage failed", e);
    }
    return result;
};

function onResized() {
    const windowWidth = document.documentElement.clientWidth;
    const windowHeight = document.documentElement.clientHeight;
    const contentWidth = browserElement.clientWidth;
    const contentHeight = browserElement.clientHeight;
    const scaleX = windowWidth / contentWidth;
    const scaleY = windowHeight / contentHeight;
    const s = Math.min(scaleX, scaleY);
    document.body.style.transform = `translate(${Math.ceil((contentWidth * s + windowWidth) / 2 - contentWidth * s)}px, ${Math.ceil((contentHeight * s + windowHeight) / 2 - contentHeight * s)}px) scale(${s})`;
    document.body.style.transformOrigin = `0px 0px`;
    document.body.style.fontFamily = activeFontStacks.squareGothic;
    const { left, top, right, bottom } = videoContainer.getBoundingClientRect();
    postMessage({
        type: "videoChanged",
        left: left * window.devicePixelRatio,
        top: top * window.devicePixelRatio,
        right: right * window.devicePixelRatio,
        bottom: bottom * window.devicePixelRatio,
        invisible: (bmlBrowser.content.invisible ?? true) || isFullScreenVideo(),
    });
}

window.addEventListener("resize", () => safeRun("onResized", onResized));

safeRun("onResized(initial)", onResized);

window.bmlBrowser = bmlBrowser;
