/**
 * 设置首页：一张实时状态卡、一张传输效率卡、四个入口。
 *
 * 顶部那张卡读的是运行时而不是已保存的偏好，因为两者不一致的时候正是有东西
 * 出问题的时候 —— 也正是这一页被打开的时候。
 *
 * 传输效率单独一张卡，而不是列表里的一行：这里是唯一会自己变化的内容，一个
 * 每秒都在变的行夹在一串静态条目中间，读起来像 bug。
 */
import { PiikTheme } from '../../piik/PiikTheme';
import { PillButtonView, RateMeterView, SettingRowView } from '../kit/PiikAtoms';
import { PAGE_ABOUT, PAGE_CONNECT, PAGE_DIAG, PAGE_SUPPORT } from './PageRegistry';
import { PiikPalette } from '../../piik/PiikPalette';

@Component
export struct SheetIndexPage {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop entryUrl: string = '';
  @Prop siteName: string = '';
  @Prop lanAddress: string = '';
  @Prop appVersion: string = '';

  /** 「复制分享地址」要复制的值，已由容器算好。 */
  @Prop invitationAddress: string = '';

  @Prop showRate: boolean = true;
  @Prop rateActive: boolean = false;
  @Prop rateHeadline: string = '';
  @Prop rateSizeText: string = '';
  @Prop rateTrafficText: string = '';
  @Prop rateLinkText: string = '';
  @Prop rateDropped: number = 0;
  @Prop rateFpsRatio: number = 0;
  @Prop rateLinkRatio: number = 0;
  @Prop linkBweKbps: number = 0;

  /** 'system' | 'light' | 'dark' — see PiikPalette.PiikThemeMode. */
  @Prop themeMode: string = 'system';
  /** The scheme actually painting, so the row can say which one that resolved to. */
  @Prop schemeIsDark: boolean = true;

  onToggleShowRate: (on: boolean) => void = (on: boolean): void => {};
  onThemeMode: (mode: string) => void = (mode: string): void => {};
  onCopyShare: () => void = (): void => {};
  onCopyDiagnostics: () => void = (): void => {};
  onOpenPage: (page: string) => void = (page: string): void => {};

  /**
   * 外观三选一里的一项。
   *
   * 三个按钮平分一行（layoutWeight 各 1），选中态用填充色 + 反色文字，未选中
   * 只用描边：这一行三个选项是同级关系，加重其中一个的边框会让它看起来像
   * 被推荐，而这里没有推荐项。
   */
  @Builder
  ThemeChoice(mode: string, label: string) {
    Text(label)
      .fontSize(12)
      .fontColor(this.themeMode === mode ? this.pal.SELECTED_INK : this.pal.INK)
      .backgroundColor(this.themeMode === mode ? this.pal.SELECTED : Color.Transparent)
      .borderRadius(PiikTheme.RADIUS_PILL)
      .border({
        width: 1.5,
        color: this.themeMode === mode ? this.pal.SELECTED : this.pal.CONTROL_EDGE
      })
      .height(PiikTheme.CONTROL_DENSE_H)
      .textAlign(TextAlign.Center)
      .layoutWeight(1)
      .onClick((): void => {
        this.onThemeMode(mode);
      })
  }

  /**
   * One row of the index.
   *
   * The whole row is the target, not just the chevron: a 12 vp arrow is a miss
   * on a phone, and the summary line is part of what the user is aiming at.
   */
  @Builder
  EntryRow(page: string, title: string, summary: string) {
    Row({ space: PiikTheme.SPACE_M }) {
      Column({ space: 2 }) {
        Text(title)
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .width('100%')
        Text(summary)
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .layoutWeight(1)
      .alignItems(HorizontalAlign.Start)

      Text('›')
        .fontSize(18)
        .fontColor(this.pal.MUTED)
    }
    .width('100%')
    .padding({ top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
    .onClick((): void => {
      this.onOpenPage(page);
    })
  }

  build() {
    Scroll() {
      Column({ space: PiikTheme.SPACE_M }) {
        Column() {
            SettingRowView({
              label: '当前地址',
              value: this.entryUrl === '' ? '未连接' : this.entryUrl,
              hint: this.siteName === '' ? '本机房间（无需外网）' : `站点：${this.siteName}`
            })
            Divider().color(this.pal.LINE).opacity(0.35)
            SettingRowView({
              label: '房间地址',
              value: this.lanAddress === '' ? '未获取' : this.lanAddress,
              hint: this.lanAddress === ''
                ? '未启用或未联网，其他设备无法加入。请连接 Wi-Fi 后重试。'
                : '其他设备在同一网络下用这个地址加入。'
            })
          }
          .width('100%')
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_S)

        // The two things worth taking off the device get a door of their own,
        // right under the card they copy from.
        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '复制分享地址',
            primary: true,
            action: (): void => {
              this.onCopyShare();
            }
          })
          PillButtonView({
            label: '复制诊断信息',
            primary: false,
            action: (): void => {
              this.onCopyDiagnostics();
            }
          })
        }
        .width('100%')

        // 外观。单独一张卡而不是塞进「语言与显示」那个网页里的开关：
        // 那是房间自己的夜间模式，改的是页面的配色；这里改的是外壳
        // （面板、状态条、启动窗、系统栏）跟着走哪一套。两者曾不一致——
        // 页面默认浅色，外壳只有深色，而 Web 组件还被固定成深色。
        Column({ space: PiikTheme.SPACE_S }) {
          Row() {
            Column({ space: 2 }) {
              Text('外观')
                .fontSize(13)
                .fontColor(this.pal.INK)
              Text(this.themeMode === 'system'
                ? `跟随系统 · 当前${this.schemeIsDark ? '深色' : '浅色'}`
                : (this.schemeIsDark ? '固定深色' : '固定浅色'))
                .fontSize(10)
                .fontColor(this.pal.MUTED)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
          }
          .width('100%')

          // 三个等宽选项，而不是一个开关：只有两态时开关够用，但「跟随系统」
          // 是第三种答案，做成开关就必须靠一个额外按钮回到自动。
          Row({ space: PiikTheme.SPACE_S }) {
            this.ThemeChoice('system', '跟随系统')
            this.ThemeChoice('light', '浅色')
            this.ThemeChoice('dark', '深色')
          }
          .width('100%')

          Text('启动画面、状态条与面板材质会一起切换；房间页面的配色由房间自己决定。')
            .fontSize(10)
            .fontColor(this.pal.MUTED)
            .width('100%')
        }
        .width('100%')
        .padding(PiikTheme.SPACE_M)
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)
        .alignItems(HorizontalAlign.Start)

        // Live throughput. Its own card rather than a row in the list above,
        // because it is the only thing here that updates on its own: a row that
        // changes every second inside a list of static entries reads as a bug.
        Column({ space: PiikTheme.SPACE_S }) {
          Row() {
            Column({ space: 2 }) {
              Text('传输效率')
                .fontSize(13)
                .fontColor(this.pal.INK)
              Text('底部状态条显示实时速率')
                .fontSize(10)
                .fontColor(this.pal.MUTED)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)

            Toggle({ type: ToggleType.Switch, isOn: this.showRate })
              .selectedColor(this.pal.ACCENT)
              .switchPointColor(this.pal.PAPER)
              .onChange((on: boolean): void => {
                this.onToggleShowRate(on);
              })
          }
          .width('100%')

          if (this.showRate) {
            Text(this.rateHeadline)
              .fontSize(12)
              .fontColor(this.rateActive ? this.pal.INK : this.pal.MUTED)
              .width('100%')
            SettingRowView({
              label: '编码尺寸',
              value: this.rateSizeText,
              hint: this.rateDropped > 0 ? `已有 ${this.rateDropped} 帧在编码前被丢弃` : '内容尺寸 → 编码尺寸'
            })
            Divider().color(this.pal.LINE).opacity(0.35)
            SettingRowView({
              label: '累计流量',
              value: this.rateTrafficText,
              hint: '本次共享已发出的字节与时长'
            })
            Divider().color(this.pal.LINE).opacity(0.35)
            SettingRowView({
              label: '链路',
              value: this.rateLinkText,
              hint: this.linkBweKbps > 0 ? '来自页面 WebRTC 统计' : '页面未上报链路数据'
            })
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
          } else {
            Text('已关闭。状态条不再显示速率，也不再读取编码器计数。')
              .fontSize(11)
              .fontColor(this.pal.MUTED)
              .width('100%')
          }
        }
        .width('100%')
        .padding(PiikTheme.SPACE_M)
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)
        .alignItems(HorizontalAlign.Start)

        Column() {
          this.EntryRow(PAGE_CONNECT, '连接与分享',
            this.siteName === '' ? '本机房间 · 局域网内可访问' : `站点 · ${this.siteName}`)
          Divider().color(this.pal.LINE).opacity(0.35)
          this.EntryRow(PAGE_DIAG, '诊断与日志', '采集状态、帧丢弃、运行日志与自检')
          Divider().color(this.pal.LINE).opacity(0.35)
          // One door for both ways of reaching the author. They used to be two
          // rows leading to two nearly empty pages: a QQ number alone on one,
          // a single QR on the other. Together they fill a page, and someone
          // with a problem finds the tip jar on the way past it.
          this.EntryRow(PAGE_SUPPORT, '交流与支持', `QQ 群 1134640904 · 微信或支付宝`)
          Divider().color(this.pal.LINE).opacity(0.35)
          this.EntryRow(PAGE_ABOUT, '关于',
            `版本 ${this.appVersion === '' ? '—' : this.appVersion} · 开源信息与更新记录`)
        }
        .width('100%')
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        // The version line stays where it was, but it is the shortest path to
        // the release history — which is what someone staring at a version
        // number is usually looking for.
        Text(this.appVersion === '' ? '关于流沙Piik' : `版本 ${this.appVersion}`)
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .textAlign(TextAlign.Center)
          .padding({ top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_L })
          .onClick((): void => {
            this.onOpenPage(PAGE_ABOUT);
          })
      }
      .width('100%')
      // Room past the last row. The index now ends in two meter bars whose
      // labels sit below the track, and without a bottom inset the final label
      // lands exactly on the scroll viewport's edge — visible only after a
      // scroll that the user has no reason to attempt.
      .padding({ bottom: PiikTheme.SPACE_L })
    }
    .layoutWeight(1)
    .scrollBar(BarState.Auto)
    .align(Alignment.Top)
  }
}