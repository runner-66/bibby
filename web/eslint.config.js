import js from "@eslint/js";
import globals from "globals";

export default [
  js.configs.recommended,
  { files: ["app.js"], languageOptions: { globals: globals.browser } },
  { files: ["worklet.js"], languageOptions: { sourceType: "script", globals: globals.audioWorklet } },
  // The browser test passes functions into the page, so it uses both sets of globals
  { files: ["test/*.js"], languageOptions: { globals: { ...globals.node, ...globals.browser } } },
];
