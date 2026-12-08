// RemoteTHZ: portable CAN diagnosis probe for Stiebel Eltron / Tecalor THZ
// heat pumps. M5Stack Cardputer ADV + M5 Unit CAN (isolated) on Port A.
//
// Boot menu:
//   1 Logging    listen-only, every frame to microSD, summaries on screen
//   2 Interface  WiFi + web UI + MCP server, active polling and writes
//   3 Model      THZ 5.5 eco / 504 / 404 / 304
//
// Protocol and entity definitions come from OneESP32ToRuleThemAll (kr0ner),
// vendored by tools/sync_upstream.sh.
//
// setup() and loop() are in src/main.cpp.
