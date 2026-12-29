// @ts-check
import { defineConfig } from "astro/config";

export default defineConfig({
  site: "https://chucktrukk.github.io",
  base: "/torpedo-search",
  output: "static",
  build: { inlineStylesheets: "always" },
});
