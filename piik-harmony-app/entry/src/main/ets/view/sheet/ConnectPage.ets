/**
 * 连接与分享：目的地输入、两种快捷模式、分享与权限入口。
 *
 * 这一页原本是主页面组件里的一个 `@Builder`，闭包 `this`，因此：
 *   - 无法在其他地方复用；
 *   - 想单独看这一页的布局，必须把 4000 行的页面整体构建起来；
 *   - 它读写哪几个状态、触发哪几个动作，只能靠通读函数体才知道。
 *
 * 现在它的输入是 `@Prop` / `@Link`，输出是回调：一眼能看出这一页依赖什么、
 * 能做什么。页面的父容器只负责把值接上来，不再需要知道这一页内部怎么排版。
 *
 * 两个字段用 `@Link` 而不是 `@Prop`：输入框和错误提示都由本页自己改写
 * （用户打字、校验失败），单向的 `@Prop` 写不回去。
 */
import { PiikTheme } from '../../piik/PiikTheme';
import { PiikSettings } from '../../piik/PiikSettings';
import { PillButtonView } from '../kit/PiikAtoms';
import { PiikPalette } from '../../piik/PiikPalette';

@Component
export struct ConnectPage {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  /** 输入框的内容，由本页 onChange 改写。 */
  @Link siteInput: string;
  /** 校验错误，由本页写入、由父容器在提交成功后清空。 */
  @Link siteError: string;
  /** 当前连接的站点名；空字符串表示本机房间。 */
  @Prop siteName: string = '';
  @Prop microphoneGranted: boolean = false;
  /** 麦克风的一句话结论，父容器已经从原生快照算好。 */
  @Prop micHint: string = '';
  @Prop permissionHint: string = '';
  @Prop permissionsBlocked: boolean = false;
  @Prop pickerExhausted: boolean = false;
  @Prop pickerHint: string = '';

  /** 提交目的地；空串表示默认站点，本机房间另有按钮。 */
  onApplySite: (value: string) => void = (value: string): void => {};
  onLocalRoom: () => void = (): void => {};
  onPicker: () => void = (): void => {};
  onPermissionSettings: () => void = (): void => {};
  onClose: () => void = (): void => {};
  /** 用「已配置的目的地」重连，而不是页面上显示的站点名。 */
  onReconnect: () => void = (): void => {};

  build() {
    Scroll() {
      Column({ space: PiikTheme.SPACE_M }) {
        Text('连接目标')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.MUTED)
          .width('100%')

        Text('留空即使用默认站点，通过它向任意网络分享。本机房间只在同一局域网内可访问。')
          .fontSize(11)
          .fontColor(this.pal.MUTED)
          .width('100%')

        // The two modes are shortcuts, not toggles: each one writes the
        // destination and reconnects, so the current state is what the runtime
        // reports, never a local guess.
        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '使用默认站点',
            primary: this.siteName === PiikSettings.DEFAULT_SITE,
            action: (): void => {
              this.siteInput = PiikSettings.DEFAULT_SITE;
              this.onApplySite(PiikSettings.DEFAULT_SITE);
            }
          })
          PillButtonView({
            label: '使用本机房间',
            primary: this.siteName === '',
            action: (): void => {
              this.onLocalRoom();
            }
          })
        }
        .width('100%')

        TextInput({ text: this.siteInput, placeholder: PiikSettings.DEFAULT_SITE })
          .type(InputType.Normal)
          .height(PiikTheme.CONTROL_H)
          .borderRadius(PiikTheme.RADIUS_S)
          .backgroundColor(this.pal.WALL_2)
          .border({ width: 1, color: this.pal.CONTROL_EDGE })
          .fontColor(this.pal.INK)
          .placeholderColor(this.pal.MUTED)
          .fontSize(13)
          .width('100%')
          .onChange((value: string): void => {
            this.siteInput = value;
            this.siteError = '';
          })

        // Says out loud what an empty field will do, at the moment it is empty:
        // the placeholder alone was read as decoration, which is how "leave it
        // blank" ended up meaning "the local room".
        if (this.siteInput.trim() === '') {
          Text(`留空将连接默认站点 ${PiikSettings.DEFAULT_SITE}`)
            .fontSize(11)
            .fontColor(this.pal.MUTED)
            .width('100%')
        }

        if (this.siteError !== '') {
          Text(this.siteError)
            .fontSize(11)
            .fontColor(this.pal.DANGER)
            .width('100%')
        }

        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '保存并连接',
            primary: true,
            action: (): void => {
              this.onApplySite(this.siteInput);
            }
          })
        }
        .width('100%')

        Text('分享与权限')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .padding({ top: PiikTheme.SPACE_S })

        // The chooser normally appears on its own while a share starts. This
        // exists because that window is short and the platform refuses the first
        // requests: without a manual door, the only way to retry is to start a
        // second share, which is what made the failure look permanent.
        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '系统选择器',
            primary: false,
            action: (): void => {
              this.onPicker();
            }
          })
          // The microphone is what commentary audio needs. Once refused, the
          // normal request API answers -1 forever without a dialog, so this is
          // the only door left; shown only while it is needed so the row does
          // not grow for users who granted everything.
          if (!this.microphoneGranted) {
            PillButtonView({
              label: '授予麦克风权限',
              primary: false,
              action: (): void => {
                this.onPermissionSettings();
              }
            })
          }
        }
        .width('100%')

        if (this.micHint !== '') {
          Text(this.micHint)
            .fontSize(11)
            .fontColor(this.microphoneGranted ? this.pal.MUTED : this.pal.DANGER)
            .width('100%')
        }

        if (this.permissionHint !== '') {
          Text(this.permissionHint)
            .fontSize(11)
            .fontColor(this.permissionHint.indexOf('已授权') >= 0 ? this.pal.MUTED : this.pal.DANGER)
            .width('100%')
        }

        if (this.permissionsBlocked) {
          Text('麦克风未授权：评论音无法采集。屏幕画面不受影响。')
            .fontSize(11)
            .fontColor(this.pal.DANGER)
            .width('100%')
        }

        if (this.pickerExhausted) {
          Text('系统选择器多次请求未被接受：本机可能不支持按窗口/应用共享，共享会录制整个屏幕。')
            .fontSize(11)
            .fontColor(this.pal.DANGER)
            .width('100%')
        }

        if (this.pickerHint !== '') {
          Text(this.pickerHint)
            .fontSize(11)
            .fontColor(this.pickerHint.indexOf('拒绝') >= 0 ? this.pal.DANGER : this.pal.MUTED)
            .width('100%')
        }

        Row({ space: PiikTheme.SPACE_M }) {
          PillButtonView({
            label: '重新连接',
            primary: false,
            action: (): void => {
              // The configured destination, not siteName: after a fallback
              // siteName is "" and reconnecting would keep the user on the local
              // room with no way back to the site they asked for.
              this.onClose();
              this.onReconnect();
            }
          })
        }
        .width('100%')

        Text('更改后会立即重新连接；正在进行的分享会中断。')
          .fontSize(10)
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