import { SVGProvider, SVGProviderOption } from "aribb24.js";
import { playRomSound } from "web-bml";
import { VideoPlayer } from "./video_player";
import {
    fontStacks,
    resolveAccessibilitySettings,
    resolveCaptionSettings,
    type AccessibilitySettings,
    type CaptionSettings,
} from "./receiver_features";

// 別途PESを受け取って字幕を描画する
export class CaptionPlayer extends VideoPlayer {
    svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    superSVG = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    captionOption: SVGProviderOption;
    public constructor(video: HTMLVideoElement, container: HTMLElement, normalFont: string = fontStacks.roundGothic) {
        super(video, container);
        this.scale(1);
        this.container.append(this.svg);
        this.container.append(this.superSVG);
        this.captionOption = {
            normalFont,
            forceStrokeColor: true,
        };
    }

    public setSource(_source: string): void {
    }

    // 字幕言語・音声モード。PES字幕の言語選択は描画ライブラリ側に
    // 選択の口が無いため、現時点では設定の保持まで。TTML字幕側では
    // selectCaptionCuesで実際に言語選択する。
    private captionSettings: CaptionSettings = resolveCaptionSettings({});
    private accessibilitySettings: AccessibilitySettings = resolveAccessibilitySettings({});

    public setCaptionSettings(settings: Partial<CaptionSettings> & Record<string, unknown>): void {
        this.captionSettings = resolveCaptionSettings({
            language: settings.language ?? settings.captionLanguage ?? this.captionSettings.language,
            audioMode: settings.audioMode ?? settings.captionAudioMode ?? this.captionSettings.audioMode,
        });
    }

    public getCaptionSettings(): CaptionSettings {
        return { ...this.captionSettings };
    }

    public setAccessibilitySettings(
        settings: Partial<AccessibilitySettings> & Record<string, unknown>,
    ): void {
        this.accessibilitySettings = resolveAccessibilitySettings({
            captionScale: settings.captionScale ?? settings.accessibilityCaptionScale
                ?? this.accessibilitySettings.captionScale,
            highContrast: settings.highContrast ?? settings.accessibilityHighContrast
                ?? this.accessibilitySettings.highContrast,
            audioGuide: settings.audioGuide ?? this.accessibilitySettings.audioGuide,
        });
        const scale = this.accessibilitySettings.captionScale / 100;
        // SVGのtransformは描画側が上書きするため、コンテナ側で拡大する
        (this.container.style as any).zoom = scale === 1 ? "" : String(scale);
        this.container.style.background = this.accessibilitySettings.highContrast ? "#000" : "";
        this.container.style.filter = this.accessibilitySettings.highContrast
            ? "contrast(1.2) saturate(1.2)"
            : "";
    }

    public getAccessibilitySettings(): AccessibilitySettings {
        return { ...this.accessibilitySettings };
    }

    pes: Uint8Array | undefined;
    pts: number | undefined;
    endTime: number | undefined;
    superEndPCR: number | undefined;

    peses: {
        pes: Uint8Array,
        pts: number,
        endTime: number,
    }[] = [];

    pcr: number | undefined;

    private renderedPts: number | undefined;
    private playbackRate = 1;

    public setPlaybackRate(rate: number) {
        this.playbackRate = Number.isFinite(rate) && rate > 0 ? rate : 1;
    }

    public updateTime(pcr: number) {
        const previous = this.pcr;
        this.pcr = pcr;
        if (previous != null && Math.abs(pcr - previous) > 10_000) {
            // 大きな時刻跳躍では文字スーパーを残さない
            this.superSVG.replaceChildren();
            this.superEndPCR = undefined;
        }
        if (this.superEndPCR != null && this.superEndPCR < this.pcr) {
            this.superSVG.replaceChildren();
            this.superEndPCR = undefined;
        }
        // 巻き戻し・追いかけ再生でも同じ字幕へ戻れるよう、直近分は保持する。
        // 保持範囲は再生速度に合わせて広げるが、際限なくは増やさない。
        const keepMillis = Math.min(30 * 60 * 1000, Math.max(3 * 60 * 1000, 3 * 60 * 1000 * this.playbackRate));
        this.peses = this.peses.filter(x => x.pts + x.endTime >= pcr - keepMillis && x.pts <= pcr + keepMillis);
        if (this.peses.length > 512) {
            this.peses.splice(0, this.peses.length - 512);
        }
        let current: typeof this.peses[number] | undefined;
        for (const pes of this.peses) {
            if (pes.pts <= pcr && pcr < pes.pts + pes.endTime) {
                current = pes;
            }
        }
        if (current == null) {
            if (this.pes != null) {
                this.svg.replaceChildren();
                this.pes = undefined;
                this.pts = undefined;
                this.endTime = undefined;
                this.renderedPts = undefined;
            }
            return;
        }
        if (this.renderedPts !== current.pts || this.pes !== current.pes) {
            this.pes = current.pes;
            this.pts = current.pts;
            this.endTime = current.endTime;
            this.svg.replaceChildren();
            this.render();
            this.renderedPts = current.pts;
        }
    }

    public push(streamId: number, pes: Uint8Array, pts?: number) {
        if (pts != null && streamId === 0xbd) {
            pts /= 90;
            if (this.pcr == null) {
                return;
            }
            const provider: SVGProvider = new SVGProvider(pes, 0);
            const estimate = provider.render({
                ...this.captionOption,
            });
            if (estimate == null) {
                return;
            }
            // 3分以上未受信ならば初期化する(TR-B14 第一分冊7.2.5.1)
            this.peses.push({ pes, pts, endTime: Math.min(Number.isFinite(estimate.endTime) ? estimate.endTime * 1000 : Number.MAX_SAFE_INTEGER, 3 * 60 * 1000) });
            this.peses.sort((a, b) => a.pts - b.pts);
        } else if (streamId === 0xbf) {
            if (this.pcr == null) {
                return;
            }
            const estimate = new SVGProvider(pes, 0).render({
                ...this.captionOption,
                data_identifier: 0x81,
            });
            if (estimate == null) {
                return;
            }
            const svgProvider = new SVGProvider(pes, 0);
            const result = svgProvider.render({
                ...this.captionOption,
                data_identifier: 0x81,
                svg: this.superSVG,
            });
            if (result?.PRA != null && this.audioNode != null && this.container.style.display !== "none") {
                playRomSound(result.PRA, this.audioNode);
            }
            this.superSVG.style.transform = `scaleY(${this.container.clientHeight / this.superSVG.clientHeight})`;
            this.superSVG.style.transformOrigin = `0px 0px`;
            this.superSVG.style.position = "absolute";
            this.superSVG.style.left = "0px";
            this.superSVG.style.top = "0px";
            this.superEndPCR = this.pcr + Math.min(Number.isFinite(estimate.endTime) ? estimate.endTime * 1000 : Number.MAX_SAFE_INTEGER, 3 * 60 * 1000);
        }
    }

    private render() {
        if (this.pes != null && this.pts != null && this.endTime != null && this.pcr != null) {
            const svgProvider = new SVGProvider(this.pes, this.pts);
            const result = svgProvider.render({
                ...this.captionOption,
                svg: this.svg,
            });
            this.svg.style.transform = `scaleY(${this.container.clientHeight / this.svg.clientHeight})`;
            this.svg.style.transformOrigin = `0px 0px`;
            if (result?.PRA != null && this.audioNode != null && this.container.style.display !== "none") {
                playRomSound(result.PRA, this.audioNode);
            }
        }
    }

    public showCC(): void {
        this.container.style.display = "";
    }

    public hideCC(): void {
        this.container.style.display = "none";
    }

    private audioNode?: AudioNode;

    public override setPRAAudioNode(audioNode?: AudioNode): void {
        this.audioNode = audioNode;
    }
}
