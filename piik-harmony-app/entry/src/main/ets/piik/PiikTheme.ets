/**
 * Geometry shared by the native shell and the Piik Web UI: spacing, radii,
 * control heights and font stacks.
 *
 * The colours used to live here too, as `static readonly` constants. They moved
 * to PiikPalette when the shell gained a light scheme — a colour is no longer a
 * constant, it is a function of the scheme, and keeping half the palette static
 * would have meant two places to look for one answer. Geometry genuinely does
 * not change with the scheme, so it stays static here.
 *
 * Values are copied from piik-src/src/client/ui/palette.css and its control
 * tokens, not invented: matching the Web UI's geometry is what makes the
 * transition from native to Web invisible instead of a visible "app chrome"
 * band.
 */
export class PiikTheme {
  /** 4pt spacing scale, matching the Web UI's control rhythm. */
  static readonly SPACE_XS: number = 4;
  static readonly SPACE_S: number = 8;
  static readonly SPACE_M: number = 12;
  static readonly SPACE_L: number = 16;
  static readonly SPACE_XL: number = 24;
  /** Control radius (--control-radius is 18px). */
  static readonly RADIUS: number = 18;
  static readonly RADIUS_S: number = 10;
  /** The Web UI's buttons are pills (border-radius: 999px). */
  static readonly RADIUS_PILL: number = 999;
  /** Control border width (--control-border-width). */
  static readonly BORDER: number = 2;
  /** Compact control height (--control-compact-size). */
  static readonly CONTROL_H: number = 44;
  /** Dense control height (--control-dense-size). */
  static readonly CONTROL_DENSE_H: number = 36;
  /** Piik's stack: system sans first, CJK fallbacks after it. */
  static readonly FONT: string = 'HarmonyOS Sans SC';
  static readonly MONO: string = 'HarmonyOS Sans Mono';
}

/** One parsed record from client.log (JSON lines, see diagnostics.Recorder). */
export interface PiikLogRecord {
  time: string;
  level: string;
  message: string;
  detail: string;
  /** The untouched line, kept so filtering can match attribute values too. */
  raw: string;
}

/**
 * Parses JSON-lines log output into display records.
 *
 * The recorder writes one JSON object per line with slog's keys (`time`,
 * `level`, `msg` plus attributes). Anything unparsable is kept as a raw line so
 * a truncated first record is visible rather than silently dropped.
 */
export function parseLogTail(raw: string, limit: number, truncated: boolean = false): PiikLogRecord[] {
  const records: PiikLogRecord[] = [];
  const lines: string[] = raw.split('\n');
  // Only a truncated tail starts mid-record. When the whole file fits in the
  // window the first line is a complete record — skipping it unconditionally
  // used to drop the startup record from every short log.
  for (let index = truncated ? 1 : 0; index < lines.length; index++) {
    const line: string = lines[index].trim();
    if (line === '') {
      continue;
    }
    records.push(parseLogLine(line));
  }
  if (records.length === 0 && raw.trim() !== '') {
    records.push(parseLogLine(raw.trim()));
  }
  return records.slice(Math.max(0, records.length - limit));
}

function parseLogLine(line: string): PiikLogRecord {
  try {
    const parsed = JSON.parse(line) as Record<string, Object>;
    const time: string = readField(parsed, 'time');
    const level: string = readField(parsed, 'level');
    const message: string = readField(parsed, 'msg');
    // slog always writes msg, but a record forwarded from another library may
    // not. Falling back to the level's usual key keeps the row readable instead
    // of showing an empty line next to a populated detail column.
    const text: string = message !== '' ? message : readField(parsed, 'message');
    // Everything that is not a standard slog key is an attribute worth showing.
    let detail: string = '';
    for (const key of Object.keys(parsed)) {
      if (key === 'time' || key === 'level' || key === 'msg' || key === 'message') {
        continue;
      }
      const value: string = readField(parsed, key);
      detail = detail === '' ? `${key}=${value}` : `${detail} ${key}=${value}`;
    }
    return {
      time: shortTime(time),
      level: level === '' ? 'info' : level,
      message: text !== '' ? text : line,
      detail: detail,
      raw: line
    };
  } catch (error) {
    return { time: '', level: 'raw', message: line, detail: '', raw: line };
  }
}

function readField(record: Record<string, Object>, key: string): string {
  const value: Object | undefined = record[key];
  if (value === undefined || value === null) {
    return '';
  }
  if (typeof value === 'string') {
    return value as string;
  }
  return JSON.stringify(value);
}

/** "2026-11-15T14:27:04.812+08:00" -> "14:27:04.812". */
function shortTime(value: string): string {
  const marker: number = value.indexOf('T');
  if (marker < 0) {
    return value;
  }
  const rest: string = value.substring(marker + 1);
  const end: number = rest.search(/[+-]|Z/);
  return end < 0 ? rest : rest.substring(0, end);
}