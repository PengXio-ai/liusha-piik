/**
 * 交流与支持：QQ 群卡片、捐赠二维码。
 *
 * 两件事一页，因为在两页上时各自都只有半屏内容，大片空墙读起来像「没做完」
 * 而不是「简洁」。合起来后阅读顺序是自然的：进来要么是出了点问题，要么是
 * 问题已经过去了 —— 后半页用一件不是写缺陷报告的事回应前半页。
 *
 * `donateChannel` 是这一页自己的状态，不进父容器：它是纯展示选择，关掉面板
 * 就该忘掉，没有任何跨页语义。这是「什么该进模型」的一条判据 —— 只有一个
 * 页面读、只有一个页面写、且不需要跨页面保持的，就不该是应用状态。
 */
import { PiikTheme } from '../../piik/PiikTheme';
import { PillButtonView, SectionTitleView } from '../kit/PiikAtoms';
import { PiikPalette } from '../../piik/PiikPalette';

/** QQ 群 the support page offers. */
export const QQ_GROUP_URL: string = 'https://qm.qq.com/q/kKjtrsrjEs';
export const QQ_GROUP_NUMBER: string = '1134640904';

/**
 * Largest the payment code is drawn, in vp.
 *
 * Was 280 vp when the code had a page to itself. It now shares the scroll with
 * the group card, and at 280 the QQ block scrolled off the first screen — so
 * the thing the page is mostly opened for was the thing pushed out of sight.
 * 236 vp still scans from a photo at arm's length.
 */
const CODE_MAX_SIDE: number = 236;

@Component
export struct SupportPage {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  /** Width available to the sheet's content, from the container's measurement. */
  @Prop contentWidth: number = 320;

  onCopy: (label: string, value: string) => void = (label: string, value: string): void => {};
  onOpenUrl: (url: string) => void = (url: string): void => {};

  @State private donateChannel: string = 'wechat';

  /**
   * Side of the payment code.
   *
   * Bounded by the sheet's own width rather than the window's: the code sits
   * inside a card inside the reading measure, so a desktop window must not make
   * it larger than a tablet's. 280 vp is the point past which the code stops
   * getting easier to scan and starts pushing the caption off screen.
   */
  private codeSize(): number {
    const inner: number = this.contentWidth - PiikTheme.SPACE_L * 2 - PiikTheme.SPACE_M * 2;
    if (inner < 180) {
      return 180;
    }
    return inner > CODE_MAX_SIDE ? CODE_MAX_SIDE : inner;
  }

  /** One half of the donation segmented control. */
  @Builder
  DonateTab(channel: string, label: string) {
    Text(label)
      .fontSize(12)
      .fontWeight(this.donateChannel === channel ? FontWeight.Medium : FontWeight.Regular)
      .fontColor(this.donateChannel === channel ? this.pal.SELECTED_INK : this.pal.INK)
      .backgroundColor(this.donateChannel === channel ? this.pal.SELECTED : Color.Transparent)
      .borderRadius(PiikTheme.RADIUS_PILL)
      .textAlign(TextAlign.Center)
      .height(PiikTheme.CONTROL_DENSE_H)
      .layoutWeight(1)
      .onClick((): void => {
        this.donateChannel = channel;
      })
  }

  build() {
    Scroll() {
      Column({ space: PiikTheme.SPACE_M }) {
        // 交流 ---------------------------------------------------------------
        SectionTitleView({ title: '交流', hint: '遇到问题、想提建议，或者只是想聊聊，都可以进群。' })

        Column({ space: PiikTheme.SPACE_XS }) {
          Row({ space: PiikTheme.SPACE_M }) {
            Column({ space: 2 }) {
              Text('QQ 群')
                .fontSize(10)
                .fontColor(this.pal.MUTED)
                .width('100%')
              Text(QQ_GROUP_NUMBER)
                .fontSize(20)
                .fontWeight(FontWeight.Medium)
                .fontColor(this.pal.INK)
                .fontFamily(PiikTheme.MONO)
                .width('100%')
                // Long-press to copy: the number is the fallback for a device
                // with no QQ, and retyping nine digits is where that fallback
                // fails.
                .copyOption(CopyOptions.LocalDevice)
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)

            Text('复制')
              .fontSize(12)
              .fontColor(this.pal.INK)
              .backgroundColor(this.pal.WALL)
              .borderRadius(PiikTheme.RADIUS_PILL)
              .border({ width: 1, color: this.pal.CONTROL_EDGE })
              .height(PiikTheme.CONTROL_DENSE_H)
              .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
              .textAlign(TextAlign.Center)
              .onClick((): void => {
                this.onCopy('群号', QQ_GROUP_NUMBER);
              })
          }
          .width('100%')

          Text('长按群号也可以复制')
            .fontSize(10)
            .fontColor(this.pal.MUTED)
            .width('100%')
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
          top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '打开 QQ 群',
            primary: true,
            action: (): void => {
              this.onOpenUrl(QQ_GROUP_URL);
            }
          })
          PillButtonView({
            label: '复制群号',
            primary: false,
            action: (): void => {
              this.onCopy('群号', QQ_GROUP_NUMBER);
            }
          })
        }
        .width('100%')

        Text('点击后会交给浏览器或 QQ 打开。若没有响应，请在 QQ 里搜索上面的群号加入。')
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')

        // 支持 ---------------------------------------------------------------
        SectionTitleView({
          title: '请我喝杯咖啡',
          hint: '流沙Piik 一直是免费的，也没有广告。如果它帮到了你，可以扫码支持一下。'
        })

        // Segmented control, not two tabs: the two channels are one choice, and
        // a seg control says "pick one" where tabs say "these are two places".
        Row({ space: PiikTheme.SPACE_XS }) {
          this.DonateTab('wechat', '微信')
          this.DonateTab('alipay', '支付宝')
        }
        .width('100%')
        .padding(PiikTheme.SPACE_XS)
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_PILL)

        // The card hugs the code instead of spanning the sheet. A full-width
        // card around a fixed-size square left a band of empty panel on each
        // side, which read as a layout that had lost its content rather than as
        // breathing room.
        Column({ space: PiikTheme.SPACE_S }) {
          Image(this.donateChannel === 'wechat'
            ? $r('app.media.donate_wechat')
            : $r('app.media.donate_alipay'))
            .width(this.codeSize())
            .height(this.codeSize())
            // Nearest-neighbour would keep the modules crisp but also keep the
            // JPEG ringing on the 支付宝 code; the default resampling is the
            // better trade at these sizes, since the codes are already ≥ 480 px
            // of real modules and are drawn at most 1.4× larger.
            .objectFit(ImageFit.Contain)
            .borderRadius(PiikTheme.RADIUS_S)
            .backgroundColor(Color.White)
            .interpolation(ImageInterpolation.High)
          Text(this.donateChannel === 'wechat' ? '微信扫一扫' : '支付宝扫一扫')
            .fontSize(11)
            .fontColor(this.pal.MUTED)
        }
        .padding(PiikTheme.SPACE_M)
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        Text('捐赠完全自愿，不影响任何功能。谢谢你的支持。')
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .textAlign(TextAlign.Center)
          .padding({ bottom: PiikTheme.SPACE_L })
      }
      .width('100%')
    }
    .layoutWeight(1)
    .scrollBar(BarState.Auto)
    .align(Alignment.Top)
  }
}