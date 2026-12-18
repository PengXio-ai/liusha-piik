/**
 * 诊断与日志：原生快照、网页侧自检、面板材质、传输效率。
 *
 * 这一页是「没有任何主机可连时唯一的可读凭证」，所以它把内核能提供的原始
 * 快照整组列出，而不是像底栏那样只给结论。
 *
 * 全部字段都是 `@Prop`：这一页只读。它唯一能做的两件事是打开日志面板和打开
 * 自检面板，都通过回调交给父容器 —— 页面在这里不持有任何开关状态，这正是
 * 之前 `openPanel` 被三处直写绕过、其中一处还漏掉了底栏恢复的原因。
 */
import { PiikTheme } from '../../piik/PiikTheme';
import { materialDiagnostics } from '../../piik/PiikMaterial';
import { PROBE_OK } from '../../web/WebScripts';
import { DiagRowView, PillButtonView, RateMeterView } from '../kit/PiikAtoms';
import { PiikPalette } from '../../piik/PiikPalette';

@Component
export struct DiagPage {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop captureVerdict: string = '';
  @Prop diagnosticRaw: string = '';
  @Prop attemptLog: string = '';
  @Prop dropStats: string = '';
  @Prop displayInfo: string = '';
  @Prop consentInfo: string = '';
  @Prop micDiag: string = '';

  @Prop logPath: string = '';
  @Prop logSize: number = 0;

  @Prop webProbeFlags: string = '';
  @Prop webProbePorts: string = '';
  /** 已由父容器算好的网页侧结论；空串表示还在探测。 */
  @Prop probeVerdict: string = '';

  @Prop rateActive: boolean = false;
  @Prop rateKbps: number = 0;
  @Prop rateFpsX10: number = 0;
  @Prop rateDropped: number = 0;
  @Prop rateSizeText: string = '';
  @Prop rateTrafficText: string = '';
  @Prop rateLinkText: string = '';
  @Prop rateFpsRatio: number = 0;
  @Prop rateLinkRatio: number = 0;
  @Prop linkBweKbps: number = 0;

  onOpenLog: () => void = (): void => {};
  onOpenCheck: () => void = (): void => {};

  build() {
    Scroll() {
      Column({ space: PiikTheme.SPACE_M }) {
        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '查看日志',
            primary: false,
            action: (): void => {
              this.onOpenLog();
            }
          })
          PillButtonView({
            label: '功能自检',
            primary: false,
            action: (): void => {
              this.onOpenCheck();
            }
          })
        }
        .width('100%')

        // Capture diagnostics. This sheet is the only place where the whole
        // snapshots are readable on a device with no attached host, which is why
        // the strip only carries the conclusion: a failure has to be
        // attributable without reinstalling the HAP.
        Column() {
          DiagRowView({ label: '结论', value: this.captureVerdict, lines: 3 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // The raw one-liner the dock used to show. Kept here because the dock
          // is a summary now, and this line is what a bug report needs.
          DiagRowView({ label: '原始状态', value: this.diagnosticRaw, lines: 4 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // FR-006 / SC-003: every candidate of this start, accepted or refused,
          // with the effective one marked.
          DiagRowView({ label: '音源阶梯', value: this.attemptLog, lines: 4 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // FR-005: why frames were dropped, class by class, so "0 frames" is
          // attributable instead of looking like an encoder fault.
          DiagRowView({ label: '丢弃归类', value: this.dropStats, lines: 3 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // D3: the display the size was derived from, next to the size written
          // into the configuration. They must agree; the row says which source
          // decided, so a divergence is visible rather than argued about.
          DiagRowView({ label: '显示与帧尺寸', value: this.displayInfo, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          DiagRowView({ label: '授权结果', value: this.consentInfo, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // FR-007: permission state, platform code and whether any callback
          // arrived, all three on one line.
          DiagRowView({ label: '麦克风', value: this.micDiag, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          // The same reading the dock carries, in full. Shown here even when the
          // switch is off: the switch is about what the bar advertises, not about
          // what a bug report is allowed to contain.
          DiagRowView({
            label: '传输效率',
            value: this.rateActive
              ? `${(this.rateKbps / 1000).toFixed(2)} Mbps · ${(this.rateFpsX10 / 10).toFixed(1)} fps · 丢弃 ${this.rateDropped}`
              : '未共享',
            lines: 2
          })
          Divider().color(this.pal.LINE).opacity(0.35)
          DiagRowView({ label: '编码尺寸', value: this.rateSizeText, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          DiagRowView({ label: '累计流量', value: this.rateTrafficText, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          DiagRowView({ label: '链路', value: this.rateLinkText, lines: 2 })
          Divider().color(this.pal.LINE).opacity(0.35)
          DiagRowView({
            label: '日志文件',
            value: this.logSize > 0 ? `${this.logSize} 字节` : '暂无',
            lines: this.logPath === '' ? 1 : 2
          })
        }
        .width('100%')
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        // The two real ratios, as meters rather than as headings: "the share is
        // running" is a number, and the panel is where it can be read exactly.
        if (this.rateActive) {
          Column({ space: PiikTheme.SPACE_M }) {
            RateMeterView({
              ratio: this.rateFpsRatio,
              label: `帧率达成 ${Math.round(this.rateFpsRatio * 100)}%`
            })
            if (this.linkBweKbps > 0) {
              RateMeterView({
                ratio: this.rateLinkRatio,
                label: `带宽占用 ${Math.round(this.rateLinkRatio * 100)}%`
              })
            }
          }
          .width('100%')
          .padding(PiikTheme.SPACE_M)
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_S)
        }

        // Reads back what the injected probe found. On a phone there is no
        // logger to attach, and all three failures it can describe look
        // identical from the outside: the share button does nothing.
        if (this.webProbeFlags !== '') {
          Text('网页侧自检')
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.MUTED)
            .width('100%')

          Text(this.webProbeFlags + (this.webProbePorts !== '' ? '\n' + this.webProbePorts : ''))
            .fontSize(11)
            .fontColor(this.pal.MUTED)
            .fontFamily(PiikTheme.MONO)
            .width('100%')

          if (this.probeVerdict !== '') {
            Text(this.probeVerdict)
              .fontSize(11)
              .fontColor(this.probeVerdict === PROBE_OK ? this.pal.MUTED : this.pal.DANGER)
              .width('100%')
          }
        }

        // "The panels look flat" has four distinct causes — old API, manifest
        // disabled, device without support, construction refused — and they are
        // identical on screen. This names the one that applies.
        Text('面板材质')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.MUTED)
          .width('100%')

        Text(materialDiagnostics())
          .fontSize(11)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .padding({ bottom: PiikTheme.SPACE_L })
      }
      .width('100%')
    }
    .layoutWeight(1)
    .scrollBar(BarState.Auto)
    .align(Alignment.Top)
  }
}