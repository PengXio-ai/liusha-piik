/**
 * The settings sheet's page table.
 *
 * Adding a page used to mean editing three places: a `PAGE_*` constant, a branch
 * in the sheet's `if/else` chain, and another branch in `sheetTitle()`. The
 * third one was the one that got forgotten, and a page that opens with the
 * previous page's title is worse than no page at all.
 *
 * Here a page is one entry. The sheet reads its title from this table and the
 * container decides whether it has a body by looking the id up, so a new page
 * cannot exist in one list and be missing from another.
 *
 * `back` is what the header arrow and the system back gesture mean on this page:
 *   - `pop`  the default. Back one level, closing the sheet at the index.
 *   - `root` back to the index but keep the sheet open. Used by pages that are a
 *            detour rather than a place (none today, kept for the next one).
 */

/** Pages inside the settings sheet. The index is the empty stack, not an entry. */
export const PAGE_ROOT: string = 'root';
export const PAGE_CONNECT: string = 'connect';
export const PAGE_DIAG: string = 'diag';
export const PAGE_SUPPORT: string = 'support';
export const PAGE_ABOUT: string = 'about';

export type PiikPageBack = 'pop' | 'root';

export class PiikPageSpec {
  readonly id: string;
  readonly title: string;
  readonly back: PiikPageBack;

  constructor(id: string, title: string, back: PiikPageBack = 'pop') {
    this.id = id;
    this.title = title;
    this.back = back;
  }
}

/** The App's own name; the index page's header. */
export const APP_TITLE: string = '流沙Piik';

/**
 * Every page that can be pushed above the index, in the order the index lists
 * them. The order is not used for rendering — the index builds its own rows,
 * because each row's summary is computed from live state.
 */
const PAGES: PiikPageSpec[] = [
  new PiikPageSpec(PAGE_CONNECT, '连接与分享'),
  new PiikPageSpec(PAGE_DIAG, '诊断与日志'),
  new PiikPageSpec(PAGE_SUPPORT, '交流与支持'),
  new PiikPageSpec(PAGE_ABOUT, '关于')
];

/**
 * Title for a page id.
 *
 * Unknown ids fall back to the App's name rather than to an empty string: an
 * empty title row collapses the header and leaves the back arrow floating over
 * the page body, which reads as a rendering bug instead of a missing entry.
 */
export function pageTitle(id: string): string {
  for (let index = 0; index < PAGES.length; index++) {
    if (PAGES[index].id === id) {
      return PAGES[index].title;
    }
  }
  return APP_TITLE;
}

/** How back behaves on a page; unknown ids get the default. */
export function pageBack(id: string): PiikPageBack {
  for (let index = 0; index < PAGES.length; index++) {
    if (PAGES[index].id === id) {
      return PAGES[index].back;
    }
  }
  return 'pop';
}