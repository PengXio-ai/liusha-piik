/**
 * 关于：品牌、开源信息、更新记录。
 *
 * 三个问题按被问到的顺序排列：这是什么、它从哪来、改了什么。顶部的标志就是
 * 启动页那一个组件本身，不是它的复制品 —— 页面从这里打开，落在用户已经见过
 * 的那块品牌上，动画是「你在哪见过它」的提醒，不是新加的装饰。
 *
 * 版本记录的数据也在这里：它只被这一页读，放进父容器只会让主文件多一段没有
 * 第二个消费者的历史数据。
 */
import { BrandMotion, PiikBrandMark } from '../../piik/PiikBrandMark';
import { PiikTheme } from '../../piik/PiikTheme';
import { PillButtonView, SectionTitleView } from '../kit/PiikAtoms';
import { PiikPalette } from '../../piik/PiikPalette';

/** Upstream project, quoted on the about page. */
const PROJECT_SITE: string = 'https://piik.tv/?lang=zh-CN';
const PROJECT_REPO: string = 'https://github.com/TNTcraftHIM/Piik';
const PROJECT_LICENSE: string = 'MIT';

/**
 * Edge length of the mark on the about page.
 *
 * Half the launch mark. The about page is a reference page, not a title screen:
 * at 120 vp the animation dominates the sheet and pushes the version and licence
 * rows below the fold on a phone.
 */
const ABOUT_MARK_SIZE: number = 92;

/**
 * One release note.
 *
 * An interface rather than a string per row: the list is read as "which version,
 * when, what changed", and a pre-formatted line only shows one column of that.
 */
interface ReleaseNote {
  version: string;
  date: string;
  summary: string;
}

/**
 * What changed, newest first, kept in step with AppScope/app.json5.
 *
 * Deliberately starts at the HarmonyOS port rather than at the Web project's own
 * history: this page is about the App the user installed, and a version number
 * the App never shipped under would only confuse a bug report.
 */
const RELEASE_NOTES: ReleaseNote[] = [
  { version: '2.6.64', date: '2026-11-21', summary: '外壳拆分为分层结构，新增传输效率实时显示与开关' },
  { version: '2.6.63', date: '2026-11-21', summary: '采集按编码帧率取帧，切换窗口即时恢复画面，降低共享时的占用' },
  { version: '2.6.62', date: '2026-11-20', summary: '底部栏收敛为单一「设置」入口，交流与捐赠合并成一页，新增本页' },
  { version: '2.6.61', date: '2026-11-19', summary: '应用改名流沙Piik，接入 AppGallery 发布签名' },
  { version: '2.6.60', date: '2026-11-19', summary: '降低端到端延迟，提升画质与音质' },
  { version: '2.6.59', date: '2026-11-19', summary: '启动页交给品牌动画接管' },
  { version: '2.6.58', date: '2026-11-19', summary: '品牌启动动画，底部工具栏收敛为只留设置' },
  { version: '2.6.57', date: '2026-11-18', summary: '性能优化，修复声音传输' }
];

@Component
export struct AboutPage {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop appVersion: string = '';

  onOpenUrl: (url: string) => void = (url: string): void => {};

  /**
   * One label/value line on the about page.
   *
   * Same geometry as SettingRow but without the hint slot: every value here is
   * short and self-explanatory, and an empty hint line would just add height.
   */
  @Builder
  AboutRow(label: string, value: string) {
    Row({ space: PiikTheme.SPACE_M }) {
      Text(label)
        .fontSize(12)
        .fontColor(this.pal.MUTED)
        .flexShrink(0)
      Text(value)
        .fontSize(12)
        .fontColor(this.pal.INK)
        .layoutWeight(1)
        .textAlign(TextAlign.End)
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .padding({ top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
  }

  build() {
    Scroll() {
      Column({ space: PiikTheme.SPACE_M }) {
        // The launch mark, at half the launch size. LOOP rather than ONCE: a
        // page the user may sit on for a minute is exactly where the heartbeat
        // belongs, and the intro plays once on entry either way.
        Column({ space: PiikTheme.SPACE_S }) {
          PiikBrandMark({ markSize: ABOUT_MARK_SIZE, markMotion: BrandMotion.LOOP })
          Text('流沙Piik')
            .fontSize(17)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.INK)
          Text('朋友之间的私密屏幕共享')
            .fontSize(11)
            .fontColor(this.pal.MUTED)
            .textAlign(TextAlign.Center)
          Text(this.appVersion === '' ? '' : `版本 ${this.appVersion}`)
            .fontSize(10)
            .fontColor(this.pal.MUTED)
            .fontFamily(PiikTheme.MONO)
        }
        .width('100%')
        .alignItems(HorizontalAlign.Center)
        .padding({ top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        // 开源信息 -----------------------------------------------------------
        SectionTitleView({ title: '开源信息', hint: '' })

        Column() {
          this.AboutRow('许可证', PROJECT_LICENSE)
          Divider().color(this.pal.LINE).opacity(0.35)
          this.AboutRow('项目来源', 'Piik（TNTcraft 与贡献者）')
          Divider().color(this.pal.LINE).opacity(0.35)
          this.AboutRow('本 App', '鸿蒙原生外壳 + 内置 Piik 运行时')
        }
        .width('100%')
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        Text('本 App 以 MIT 许可证分发。屏幕共享、房间与信令由内置的 Piik 开源项目实现，鸿蒙外壳负责窗口、采集与权限。')
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')

        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '访问官网',
            primary: false,
            action: (): void => {
              this.onOpenUrl(PROJECT_SITE);
            }
          })
          PillButtonView({
            label: '查看源码',
            primary: false,
            action: (): void => {
              this.onOpenUrl(PROJECT_REPO);
            }
          })
        }
        .width('100%')

        // 更新记录 -----------------------------------------------------------
        SectionTitleView({ title: '更新记录', hint: '' })

        Column() {
          ForEach(RELEASE_NOTES, (note: ReleaseNote, index: number) => {
            Column({ space: 2 }) {
              Row({ space: PiikTheme.SPACE_S }) {
                Text(note.version)
                  .fontSize(12)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(this.pal.INK)
                  .fontFamily(PiikTheme.MONO)
                // The installed build is marked rather than listed separately:
                // "which of these am I running" is the question the list is
                // being read to answer.
                if (note.version === this.appVersion) {
                  Text('当前')
                    .fontSize(9)
                    .fontColor(this.pal.SELECTED_INK)
                    .backgroundColor(this.pal.SELECTED)
                    .borderRadius(PiikTheme.RADIUS_PILL)
                    .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                }
                Text(note.date)
                  .fontSize(10)
                  .fontColor(this.pal.MUTED)
                  .fontFamily(PiikTheme.MONO)
                  .layoutWeight(1)
                  .textAlign(TextAlign.End)
              }
              .width('100%')

              Text(note.summary)
                .fontSize(10)
                .fontColor(this.pal.MUTED)
                .width('100%')
            }
            .width('100%')
            .alignItems(HorizontalAlign.Start)
            .padding({ top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_S })

            if (index < RELEASE_NOTES.length - 1) {
              Divider().color(this.pal.LINE).opacity(0.35)
            }
          }, (note: ReleaseNote): string => note.version)
        }
        .width('100%')
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_S)

        Text('Copyright © 2026 TNTcraft 与 Piik 贡献者')
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .textAlign(TextAlign.Center)
          .padding({ top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_L })
      }
      .width('100%')
    }
    .layoutWeight(1)
    .scrollBar(BarState.Auto)
    .align(Alignment.Top)
  }
}