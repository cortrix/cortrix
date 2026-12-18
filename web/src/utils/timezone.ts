// Timezone helpers.
//
// API timestamp formats vary by field: Operation Log uses Unix epoch-ms,
// user creation times use epoch seconds, and chat sessions use ISO strings.
// These helpers format Date values in the display zone and convert calendar
// filters back to Unix epoch-ms for the Operation Log API.

// Curated, always-available zones. `Intl.supportedValuesOf('timeZone')` is
// the full IANA list, but it is only declared in the ES2022 lib while this
// project compiles against ES2020 — so it is reached through a narrow cast
// and this list stays as the fallback / minimum guarantee.
export const TIMEZONES = [
  'UTC',
  'Asia/Shanghai',
  'Asia/Hong_Kong',
  'Asia/Taipei',
  'Asia/Tokyo',
  'Asia/Seoul',
  'Asia/Singapore',
  'Asia/Kolkata',
  'Asia/Dubai',
  'Europe/London',
  'Europe/Berlin',
  'Europe/Paris',
  'Europe/Madrid',
  'Europe/Moscow',
  'America/New_York',
  'America/Chicago',
  'America/Denver',
  'America/Los_Angeles',
  'America/Toronto',
  'America/Sao_Paulo',
  'Australia/Sydney',
  'Pacific/Auckland',
];

// Some Intl runtimes still enumerate these older CLDR identifiers.
const RENAMED_TIMEZONES = new Map([
  ['Africa/Asmera', 'Africa/Asmara'],
  ['America/Coral_Harbour', 'America/Atikokan'],
  ['America/Godthab', 'America/Nuuk'],
  ['Asia/Calcutta', 'Asia/Kolkata'],
  ['Asia/Katmandu', 'Asia/Kathmandu'],
  ['Asia/Rangoon', 'Asia/Yangon'],
  ['Asia/Saigon', 'Asia/Ho_Chi_Minh'],
  ['Asia/Ulan_Bator', 'Asia/Ulaanbaatar'],
  ['Atlantic/Faeroe', 'Atlantic/Faroe'],
  ['Europe/Kiev', 'Europe/Kyiv'],
  ['Pacific/Enderbury', 'Pacific/Kanton'],
  ['Pacific/Ponape', 'Pacific/Pohnpei'],
  ['Pacific/Truk', 'Pacific/Chuuk'],
]);

type SupportedValuesOf = (key: string) => string[];

function allIanaTimezones(): string[] {
  try {
    const supportedValuesOf = (
      Intl as unknown as { supportedValuesOf?: SupportedValuesOf }
    ).supportedValuesOf;
    if (typeof supportedValuesOf === 'function') {
      return supportedValuesOf.call(Intl, 'timeZone');
    }
  } catch {
    // Older runtimes: fall through to the curated list.
  }
  return [];
}

/** The browser's own timezone, with a safe fallback. */
export function getSystemTimezone(): string {
  try {
    const tz = Intl.DateTimeFormat().resolvedOptions().timeZone;
    return tz || 'UTC';
  } catch {
    return 'UTC';
  }
}

/** True when `tz` is a zone this runtime can actually format with. */
export function isValidTimezone(tz: string): boolean {
  if (!tz) return false;
  try {
    getPartsFormatter(tz);
    return true;
  } catch {
    return false;
  }
}

function preferRenamedTimezone(timeZone: string): string {
  const renamed = RENAMED_TIMEZONES.get(timeZone);
  return renamed && isValidTimezone(renamed) ? renamed : timeZone;
}

/** Resolve a saved or system timezone for display in the picker. */
export function getTimezonePickerValue(timeZone: string): string {
  if (!isValidTimezone(timeZone)) return timeZone;
  return preferRenamedTimezone(getPartsFormatter(timeZone).resolvedOptions().timeZone);
}

/**
 * Offer the runtime's primary zones alongside UTC, the curated fallback,
 * and the browser's zone. Prefer current names where the runtime accepts them.
 */
export function listTimezones(): string[] {
  const zones = new Set<string>(['UTC', getTimezonePickerValue(getSystemTimezone())]);
  for (const tz of TIMEZONES) zones.add(tz);
  for (const tz of allIanaTimezones()) zones.add(preferRenamedTimezone(tz));
  return Array.from(zones);
}

interface DateParts {
  year: number;
  month: number;
  day: number;
  hour: number;
  minute: number;
  second: number;
}

// Validation, display with or without seconds, and offset calculations share
// the same formatToParts options.
const partsFormatters = new Map<string, Intl.DateTimeFormat>();

function getPartsFormatter(timeZone: string): Intl.DateTimeFormat {
  const cached = partsFormatters.get(timeZone);
  if (cached) return cached;
  const formatter = new Intl.DateTimeFormat('en-US', {
    timeZone,
    year: 'numeric',
    month: '2-digit',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
    hourCycle: 'h23',
  });
  partsFormatters.set(timeZone, formatter);
  return formatter;
}

function partsInZone(date: Date, formatter: Intl.DateTimeFormat): DateParts {
  const parts = formatter.formatToParts(date);
  const map: Record<string, string> = {};
  for (const part of parts) {
    if (part.type !== 'literal') map[part.type] = part.value;
  }
  return {
    year: Number(map.year),
    month: Number(map.month),
    day: Number(map.day),
    hour: Number(map.hour),
    minute: Number(map.minute),
    second: Number(map.second),
  };
}

/**
 * Offset of `timeZone` at `date`, in milliseconds east of UTC
 * (Asia/Shanghai => +8h).
 */
export function timezoneOffsetMs(date: Date, timeZone: string): number {
  const p = partsInZone(date, getPartsFormatter(timeZone));
  const asUtc = Date.UTC(p.year, p.month - 1, p.day, p.hour, p.minute, p.second);
  // formatToParts drops milliseconds, so compare against the truncated instant.
  return asUtc - Math.floor(date.getTime() / 1000) * 1000;
}

/**
 * Convert a wall-clock time in `timeZone` to the corresponding UTC instant.
 *
 * `wall` is expressed as its UTC-epoch pseudo value (i.e. the same fields the
 * picker shows). Use the earliest match for a repeated time, or the first
 * instant after a forward jump that skips it.
 */
function zonedWallClockToUtc(wall: number, timeZone: string): number {
  const first = wall - timezoneOffsetMs(new Date(wall), timeZone);
  const second = wall - timezoneOffsetMs(new Date(first), timeZone);
  if (first === second || second + timezoneOffsetMs(new Date(second), timeZone) === wall) {
    // A probe one day earlier can see the offset before a rollback even
    // when both initial probes landed after it.
    const earlier = wall - timezoneOffsetMs(new Date(second - 86_400_000), timeZone);
    if (earlier < second && earlier + timezoneOffsetMs(new Date(earlier), timeZone) === wall) {
      return earlier;
    }
    return second;
  }

  // The two candidates straddle the gap. Find the transition itself when
  // midnight falls anywhere inside the skipped interval.
  let before = Math.min(first, second);
  let after = Math.max(first, second);
  while (after - before > 1) {
    const midpoint = before + Math.floor((after - before) / 2);
    if (midpoint + timezoneOffsetMs(new Date(midpoint), timeZone) < wall) {
      before = midpoint;
    } else {
      after = midpoint;
    }
  }
  return after;
}

/**
 * Format an instant as `YYYY-MM-DD HH:mm` in `timeZone`, with optional seconds.
 *
 * `formatToParts` is used rather than `format()` because `format()` output
 * is locale-shaped (`Jan 15, 2026, 08:00`) and cannot be sliced safely.
 */
export function formatInTimezone(date: Date, timeZone: string, includeSeconds = false): string {
  if (Number.isNaN(date.getTime())) return '—';
  const zone = isValidTimezone(timeZone) ? timeZone : 'UTC';
  const p = partsInZone(date, getPartsFormatter(zone));
  const pad = (n: number) => String(n).padStart(2, '0');
  const minutes = `${p.year}-${pad(p.month)}-${pad(p.day)} ${pad(p.hour)}:${pad(p.minute)}`;
  return includeSeconds ? `${minutes}:${pad(p.second)}` : minutes;
}

/**
 * Format a server timestamp that may arrive either as epoch-ms (the C++ API
 * sends `last_used_at` as an int64 Unix-ms) or as an ISO-8601 string.
 *
 * Returns only the calendar date, matching the column it fills.
 */
export function formatDateOnly(
  value: string | number | null | undefined,
  timeZone: string,
): string {
  if (value == null || value === '') return '—';
  let date: Date;
  if (typeof value === 'number') {
    // Values below 1e12 are seconds (the API mixes both units).
    date = new Date(value < 1_000_000_000_000 ? value * 1000 : value);
  } else {
    date = new Date(value);
    if (Number.isNaN(date.getTime())) {
      // Not a parseable date — fall back to the raw prefix rather than '—',
      // so an unexpected shape is still readable.
      return value.slice(0, 10);
    }
  }
  if (Number.isNaN(date.getTime())) return '—';
  return formatInTimezone(date, timeZone).slice(0, 10);
}

/**
 * Convert a `YYYY-MM-DD` input value to the UTC instant of that calendar day
 * in `timeZone` (start of day, or the last millisecond of the day).
 *
 * The date filter must use the same zone as the table, otherwise "today"
 * would select a different window than the one displayed.
 *
 * The end of day is derived from the *next* day's start rather than by
 * adding 24h to this day's start: on a DST transition day the local day is
 * 23 or 25 hours long, and a fixed 24h offset would spill into the next
 * calendar day (or cut the day short).
 */
export function dateToMs(
  value: string,
  endOfDay: boolean,
  timeZone: string,
): number | undefined {
  if (!value) return undefined;
  const match = /^(\d{4})-(\d{2})-(\d{2})$/.exec(value);
  if (!match) return undefined;
  const zone = isValidTimezone(timeZone) ? timeZone : 'UTC';
  const year = Number(match[1]);
  const month = Number(match[2]);
  const day = Number(match[3]);
  const base = Date.UTC(year, month - 1, day, 0, 0, 0);
  if (Number.isNaN(base)) return undefined;
  if (!endOfDay) return zonedWallClockToUtc(base, zone);
  const nextDayStart = zonedWallClockToUtc(base + 86_400_000, zone);
  return nextDayStart - 1;
}
