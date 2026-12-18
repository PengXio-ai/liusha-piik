export const subscribe: (callback: (kind: number, payload: string) => void) => void;
export const start: (configuration: string) => number;
export const close: () => number;
export const state: () => number;
export const trustedUrl: (url: string) => boolean;
export const microphonesResult: (token: number, payload: string) => number;
export const audioFrameBytes: () => number;
