// SPDX-License-Identifier: AGPL-3.0-or-later
import { execFileSync } from "node:child_process";
import { test } from "node:test";
import { join } from "node:path";
import { tmpDir } from "../../../host/leftovers.ts";
import { ccSanitized, HAVE_CC } from "../../../host/testing.ts";

for (const name of ["scan", "session", "pixels", "nv12", "rate"]) {
  const arm = name === "pixels" || name === "nv12";
  const skip = !HAVE_CC || process.platform === "win32" || (arm && process.arch !== "arm64");
  test(`G2 ${name}`, { skip }, () => {
    const bin = join(tmpDir("tg-g2-"), name);
    ccSanitized(bin, join(import.meta.dirname, `g2_${name}_test.c`), ["-O2", "-lm"]);
    execFileSync(bin);
  });
}
