import { useLayoutEffect, type RefObject } from "react";
import { applyVideoRotation, type VideoFit, type VideoRotation } from "../../media/video-geometry";

// useVideoRotation keeps the picture inside its cell and reports the source's
// own shape so the cell can match it.
//
// The stage used to be a fixed 16:9 box, which was right while every share was
// the whole panel. A window share encodes the window's own rectangle — 1108x748
// on the device this was measured on — and a 16:9 box then letterboxes a correct
// picture into a wide frame, which reads as "the share did not fill the screen"
// even though the encoder did exactly what was asked. `--picture-aspect` is set
// from the source dimensions and the stage uses it when it is present, so the
// picture and its frame agree whatever the share's shape is.
export function useVideoRotation(videoRef: RefObject<HTMLVideoElement | null>, fit: VideoFit | undefined, rotation: VideoRotation): void {
  useLayoutEffect(() => {
    const video = videoRef.current;
    if (!video) return;
    const refresh = () => {
      applyVideoRotation(video, rotation);
      const sourceWidth = video.videoWidth;
      const sourceHeight = video.videoHeight;
      if (!sourceWidth || !sourceHeight) return;
      const sideways = rotation === 90 || rotation === 270;
      const width = sideways ? sourceHeight : sourceWidth;
      const height = sideways ? sourceWidth : sourceHeight;
      // Reduced to a small pair of integers so the value is stable across
      // frames: a per-frame "1108 / 748" would rewrite the custom property on
      // every resize tick for no visual change.
      const divisor = greatestCommonDivisor(width, height);
      video.style.setProperty("--picture-aspect", `${width / divisor} / ${height / divisor}`);
      video.closest<HTMLElement>(".lr-tv-screen")?.style.setProperty("--stage-aspect", `${width} / ${height}`);
    };
    refresh();
    const observer = new ResizeObserver(refresh);
    observer.observe(video);
    video.addEventListener("resize", refresh);
    video.addEventListener("loadedmetadata", refresh);
    return () => {
      observer.disconnect();
      video.removeEventListener("resize", refresh);
      video.removeEventListener("loadedmetadata", refresh);
    };
  }, [videoRef, fit, rotation]);
}

function greatestCommonDivisor(a: number, b: number): number {
  let x = Math.round(a), y = Math.round(b);
  while (y) [x, y] = [y, x % y];
  return x || 1;
}
