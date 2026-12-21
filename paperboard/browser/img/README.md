# Picture decoders for browse

Third-party code, kept as downloaded except where marked `PaperS3` in the source.

| Folder | What | From | Version | Licence |
|---|---|---|---|---|
| tjpgd | TJpgDec, baseline JPEG | elm-chan.org/fsw/tjpgd (tjpgd3.zip) | R0.03 | ChaN's: free use, keep the notice in source |
| pngle | pngle, streaming PNG, with miniz's inflate | github.com/kikuchan/pngle | b1c6819 (2025-05-18) | MIT (pngle/LICENSE); miniz v1.15: public domain |
| gifdec | gifdec, GIF | github.com/lecram/gifdec | 1dcbae1 (2021-12-04) | public domain (gifdec/README) |

Changes (`PaperS3`):
- tjpgd/tjpgdcnf.h: grey output (JD_FORMAT 2), JD_FASTDECODE 1 (32-bit CPU).
- gifdec: with `gd_no_canvas` set, no full-size buffers; each pixel of a frame goes to `gif->put`
  and finished rows to `gif->rows_done` (interlaced frames are refused); `gif->interlaced`.

How browse uses them: ../picture.h.
