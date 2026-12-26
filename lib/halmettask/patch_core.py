#!/usr/bin/env python3
"""
Pre-build patch: inject the HALMET core hooks at build time so that the
COMMITTED core files stay byte-identical to upstream (wellenvogel/esp32-nmea2000).

Ground rule: upstream files are never modified in git. This halmet-owned
pre-script applies the needed deltas to the working tree during the PlatformIO
pre stage (same mechanism as patch_webserver_cache.py), then the compiler sees
the patched sources. Idempotent (an applied op is detected by its replace-text
and skipped); if an anchor disappears or becomes ambiguous - i.e. upstream
drifted - the build FAILS LOUDLY instead of silently producing firmware
without the HALMET hooks.

Ops (generated from the verified upstream->hooked deltas; see git history of
this script for the regeneration):
  src/main.cpp        - HALMET_BLE_ONLY guards (wifi/webserver/mdns/updater off),
                        createApiRequest decl + factory impl + SetConfigRequest
  lib/api/GwApi.h     - createApiRequest pure virtual
  lib/usercode/GwUserCode.cpp - createApiRequest forwarding override
Plus: overrides the GWDEVVERSION define with $HALMET_FW_VERSION (runs after
extra_script.py in the extra_scripts order, replacing its dev<date> default -
this is what makes "git tag v0.1.0" name the firmware 0.1.0).

NOTE: after any build, the patched core files show as modified in git status
when skip-worktree is NOT set. Keep them out of commits:
    git update-index --skip-worktree src/main.cpp lib/api/GwApi.h \
        lib/usercode/GwUserCode.cpp lib/gwwebserver/GwWebServer.cpp
"""
Import("env")  # noqa: F821
import json
import os
import sys
from datetime import datetime

OPS = json.loads(r'''[
 {
  "name": "main:gwWifi-instance",
  "file": "src/main.cpp",
  "find": "GwWifi gwWifi(&config,&logger,fixedApPass);\n",
  "replace": "#ifndef HALMET_BLE_ONLY\nGwWifi gwWifi(&config,&logger,fixedApPass);\n#endif\n"
 },
 {
  "name": "main:webserver-instance",
  "file": "src/main.cpp",
  "find": "GwWebServer webserver(&logger,&mainQueue,80);\n",
  "replace": "#ifndef HALMET_BLE_ONLY\nGwWebServer webserver(&logger,&mainQueue,80);\n#endif\n"
 },
 {
  "name": "main:updater-instance",
  "file": "src/main.cpp",
  "find": "GwUpdate updater(&logger,&webserver,&checkPass);\n",
  "replace": "#ifndef HALMET_BLE_ONLY\nGwUpdate updater(&logger,&webserver,&checkPass);\n#endif\n"
 },
 {
  "name": "main:ap-pass-log",
  "file": "src/main.cpp",
  "find": "  logger.logString(\"wifi AP pass: %s\",fixedApPass? gwWifi.AP_password:config.getString(config.apPassword).c_str());\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n  logger.logString(\"wifi AP pass: %s\",fixedApPass? gwWifi.AP_password:config.getString(config.apPassword).c_str());\n#endif\n"
 },
 {
  "name": "main:gwWifi-loop",
  "file": "src/main.cpp",
  "find": "  gwWifi.loop();\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n  gwWifi.loop();\n#endif\n"
 },
 {
  "name": "main:wifi-setup-mdns",
  "file": "src/main.cpp",
  "find": "  gwWifi.setup();\n  MDNS.begin(config.getConfigItem(config.systemName)->asCString());\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n  gwWifi.setup();\n  MDNS.begin(config.getConfigItem(config.systemName)->asCString());\n#endif\n"
 },
 {
  "name": "main:getStatus-wifi-block",
  "file": "src/main.cpp",
  "find": "    status.wifiApOn=gwWifi.isApActive();\n    status.wifiClientOn=gwWifi.isClientActive();\n    status.wifiClientConnected=gwWifi.clientConnected();\n    status.wifiApIp=gwWifi.apIP();\n    status.systemName=systemName->asString();\n    status.wifiApPass=config.getString(config.apPassword);\n    status.wifiClientIp=WiFi.localIP().toString();\n    status.wifiClientSSID=config.getString(config.wifiSSID);\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n    status.wifiApOn=gwWifi.isApActive();\n    status.wifiClientOn=gwWifi.isClientActive();\n    status.wifiClientConnected=gwWifi.clientConnected();\n    status.wifiApIp=gwWifi.apIP();\n    status.wifiApPass=config.getString(config.apPassword);\n    status.wifiClientIp=WiFi.localIP().toString();\n    status.wifiClientSSID=config.getString(config.wifiSSID);\n#endif\n    status.systemName=systemName->asString();\n"
 },
 {
  "name": "main:json-status-wifi-block",
  "file": "src/main.cpp",
  "find": "    status[\"wifiConnected\"] = gwWifi.clientConnected();\n    status[\"wifiSSID\"] = config.getString(GwConfigDefinitions::wifiSSID);\n    status[\"clientIP\"] = WiFi.localIP().toString();\n    status[\"apIp\"] = gwWifi.apIP();\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n    status[\"wifiConnected\"] = gwWifi.clientConnected();\n    status[\"wifiSSID\"] = config.getString(GwConfigDefinitions::wifiSSID);\n    status[\"clientIP\"] = WiFi.localIP().toString();\n    status[\"apIp\"] = gwWifi.apIP();\n#else\n    status[\"wifiConnected\"] = false;\n    status[\"wifiSSID\"] = \"\";\n    status[\"clientIP\"] = \"\";\n    status[\"apIp\"] = \"\";\n#endif\n"
 },
 {
  "name": "main:webserver-handlers-block",
  "file": "src/main.cpp",
  "find": "  webserver.registerMainHandler(\"/api/reset\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new ResetRequest(request->arg(\"_hash\"));\n  });\n  webserver.registerMainHandler(\"/api/capabilities\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new CapabilitiesRequest();\n  });\n  webserver.registerMainHandler(\"/api/converterInfo\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new ConverterInfoRequest();\n  });\n  webserver.registerMainHandler(\"/api/status\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new StatusRequest(); });\n  webserver.registerMainHandler(\"/api/config\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new ConfigRequest(); });\n  webserver.registerMainHandler(\"/api/resetConfig\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new ResetConfigRequest(request->arg(\"_hash\")); });\n  webserver.registerMainHandler(\"/api/boatData\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new BoatDataRequest(); });\n  webserver.registerMainHandler(\"/api/boatDataString\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new BoatDataStringRequest(); });                              \n  webserver.registerMainHandler(\"/api/xdrExample\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String mapping=request->arg(\"mapping\");\n                                double value=atof(request->arg(\"value\").c_str());\n                                return new XdrExampleRequest(mapping,value); \n                              });\n  webserver.registerMainHandler(\"/api/xdrUnmapped\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new XdrUnMappedRequest(); });                              \n  webserver.registerMainHandler(\"/api/checkPass\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String hash=request->arg(\"hash\");\n                                return new CheckPassRequest(hash); \n                              });\n  /* uncomment to add a delay test\n  webserver.registerMainHandler(\"/api/testTime\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String time=request->arg(\"time\");\n                                return new TestTimeRequest(time); \n                              });\n  */\n  webserver.registerMainHandler(\"/api/n2kDeviceList\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new N2kDeviceListRequest(); });\n  webserver.registerPostHandler(\"/api/setConfig\",\n                              [](AsyncWebServerRequest *request){\n\n                              },\n                              handleConfigRequestData);\n  webserver.registerHandler(\"/api/calibrate\",[](AsyncWebServerRequest *request){\n                              const String name=request->arg(\"name\");\n                              double value;\n                              if (! apiImpl->getCalibrationValue(name,value)){\n                                request->send(400, \"text/plain\", \"name not found\");\n                                return;\n                              }\n                              char buffer[30];\n                              snprintf(buffer,29,\"%g\",value);\n                              buffer[29]=0;\n                              request->send(200,\"text/plain\",buffer);    \n  });\n  webserver.registerHandler((USERPREFIX+\"*\").c_str(),[](AsyncWebServerRequest *req){\n                              String turl=req->url().substring(USERPREFIX.length());\n                              logger.logDebug(GwLog::DEBUG,\"user web request for %s\",turl.c_str());\n                              userCodeHandler.handleWebRequest(turl,req);\n  });\n\n  webserver.begin();\n",
  "replace": "#ifndef HALMET_BLE_ONLY\n  webserver.registerMainHandler(\"/api/reset\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new ResetRequest(request->arg(\"_hash\"));\n  });\n  webserver.registerMainHandler(\"/api/capabilities\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new CapabilitiesRequest();\n  });\n  webserver.registerMainHandler(\"/api/converterInfo\", [](AsyncWebServerRequest *request)->GwRequestMessage *{\n    return new ConverterInfoRequest();\n  });\n  webserver.registerMainHandler(\"/api/status\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new StatusRequest(); });\n  webserver.registerMainHandler(\"/api/config\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new ConfigRequest(); });\n  webserver.registerMainHandler(\"/api/resetConfig\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new ResetConfigRequest(request->arg(\"_hash\")); });\n  webserver.registerMainHandler(\"/api/boatData\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new BoatDataRequest(); });\n  webserver.registerMainHandler(\"/api/boatDataString\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new BoatDataStringRequest(); });                              \n  webserver.registerMainHandler(\"/api/xdrExample\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String mapping=request->arg(\"mapping\");\n                                double value=atof(request->arg(\"value\").c_str());\n                                return new XdrExampleRequest(mapping,value); \n                              });\n  webserver.registerMainHandler(\"/api/xdrUnmapped\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new XdrUnMappedRequest(); });                              \n  webserver.registerMainHandler(\"/api/checkPass\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String hash=request->arg(\"hash\");\n                                return new CheckPassRequest(hash); \n                              });\n  /* uncomment to add a delay test\n  webserver.registerMainHandler(\"/api/testTime\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { \n                                String time=request->arg(\"time\");\n                                return new TestTimeRequest(time); \n                              });\n  */\n  webserver.registerMainHandler(\"/api/n2kDeviceList\", [](AsyncWebServerRequest *request)->GwRequestMessage *\n                              { return new N2kDeviceListRequest(); });\n  webserver.registerPostHandler(\"/api/setConfig\",\n                              [](AsyncWebServerRequest *request){\n\n                              },\n                              handleConfigRequestData);\n  webserver.registerHandler(\"/api/calibrate\",[](AsyncWebServerRequest *request){\n                              const String name=request->arg(\"name\");\n                              double value;\n                              if (! apiImpl->getCalibrationValue(name,value)){\n                                request->send(400, \"text/plain\", \"name not found\");\n                                return;\n                              }\n                              char buffer[30];\n                              snprintf(buffer,29,\"%g\",value);\n                              buffer[29]=0;\n                              request->send(200,\"text/plain\",buffer);    \n  });\n  webserver.registerHandler((USERPREFIX+\"*\").c_str(),[](AsyncWebServerRequest *req){\n                              String turl=req->url().substring(USERPREFIX.length());\n                              logger.logDebug(GwLog::DEBUG,\"user web request for %s\",turl.c_str());\n                              userCodeHandler.handleWebRequest(turl,req);\n  });\n\n  webserver.begin();\n#endif\n"
 },
 {
  "name": "main:api-decl",
  "file": "src/main.cpp",
  "find": "  virtual void sendN2kMessage(const tN2kMsg &msg,bool convert)\n",
  "replace": "  virtual GwRequestMessage *createApiRequest(const String &command,\n                                             const String &arg1,\n                                             const String &arg2,\n                                             double argValue) override;\n  virtual void sendN2kMessage(const tN2kMsg &msg,bool convert)\n"
 },
 {
  "name": "main:setconfig-class",
  "file": "src/main.cpp",
  "find": "class N2kDeviceListRequest : public GwRequestMessage\n",
  "replace": "class SetConfigRequest : public GwRequestMessage\n{\n  String hash;\n  std::map<String,String> values;\npublic:\n  SetConfigRequest(String hash, const std::map<String,String>& values)\n    : GwRequestMessage(F(\"application/json\"),F(\"setConfig\")), hash(hash), values(values) {}\n\nprotected:\n  virtual void processRequest()\n  {\n    if (!checkPass(hash)) {\n      result=JSON_INVALID_PASS;\n      return;\n    }\n    for (const auto &entry : values) {\n      config.updateValue(entry.first, entry.second);\n    }\n    result=JSON_OK;\n    logger.flush();\n    logger.logDebug(GwLog::DEBUG,\"Heap free=%ld, minFree=%ld\",\n      (long)xPortGetFreeHeapSize(),(long)xPortGetMinimumEverFreeHeapSize());\n    logger.flush();\n    delayedRestart();\n  }\n};\n\nclass N2kDeviceListRequest : public GwRequestMessage\n"
 },
 {
  "name": "main:api-factory-impl",
  "file": "src/main.cpp",
  "find": "void handleConfigRequestData(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){\n",
  "replace": "GwRequestMessage *ApiImpl::createApiRequest(const String &command,\n                                             const String &arg1,\n                                             const String &arg2,\n                                             double argValue)\n{\n  if (command == \"status\") return new StatusRequest();\n  if (command == \"checkPass\") return new CheckPassRequest(arg1);\n  if (command == \"capabilities\") return new CapabilitiesRequest();\n  if (command == \"converterInfo\") return new ConverterInfoRequest();\n  if (command == \"config\") return new ConfigRequest();\n  if (command == \"resetConfig\") return new ResetConfigRequest(arg1);\n  if (command == \"boatData\") return new BoatDataRequest();\n  if (command == \"boatDataString\") return new BoatDataStringRequest();\n  if (command == \"xdrExample\") return new XdrExampleRequest(arg1,argValue);\n  if (command == \"xdrUnmapped\") return new XdrUnMappedRequest();\n  if (command == \"testTime\") return new TestTimeRequest(arg1);\n  if (command == \"n2kDeviceList\") return new N2kDeviceListRequest();\n  if (command == \"reset\") return new ResetRequest(arg1);\n  if (command == \"setConfig\") {\n    std::map<String,String> values;\n    DynamicJsonDocument doc(4096);\n    DeserializationError error=deserializeJson(doc,arg2);\n    if (!error) {\n      JsonObject object=doc.as<JsonObject>();\n      for (JsonPair item : object) {\n        if (item.value().is<const char *>()) values[String(item.key().c_str())]=String(item.value().as<const char *>());\n        else values[String(item.key().c_str())]=item.value().as<String>();\n      }\n    }\n    return new SetConfigRequest(arg1,values);\n  }\n  return nullptr;\n}\n\nvoid handleConfigRequestData(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){\n"
 },
 {
  "name": "api:createApiRequest-virtual",
  "file": "lib/api/GwApi.h",
  "find": "        virtual void sendN2kMessage(const tN2kMsg &msg, bool convert=true)=0;\n",
  "replace": "        virtual class GwRequestMessage *createApiRequest(const String &command,\n                                                          const String &arg1=\"\",\n                                                          const String &arg2=\"\",\n                                                          double argValue=0)=0;\n        virtual void sendN2kMessage(const tN2kMsg &msg, bool convert=true)=0;\n"
 },
 {
  "name": "usercode:createApiRequest-override",
  "file": "lib/usercode/GwUserCode.cpp",
  "find": "    virtual void sendN2kMessage(const tN2kMsg &msg,bool convert)\n",
  "replace": "    virtual GwRequestMessage *createApiRequest(const String &command,\n                                               const String &arg1,\n                                               const String &arg2,\n                                               double argValue) override\n    {\n        return api->createApiRequest(command,arg1,arg2,argValue);\n    }\n    virtual void sendN2kMessage(const tN2kMsg &msg,bool convert)\n"
 }
]''')


def apply_ops(project_dir):
    for op in OPS:
        path = os.path.join(project_dir, op["file"])
        if not os.path.exists(path):
            sys.exit("[patch_core] FATAL: %s not found at %s" % (op["file"], path))
        with open(path, "r") as fh:
            content = fh.read()
        if op["replace"] in content:
            print("[patch_core] %s: already applied" % op["name"])
            continue
        count = content.count(op["find"])
        if count != 1:
            sys.exit("[patch_core] FATAL: anchor for %s found %d times in %s - "
                     "upstream drifted or file was hand-edited. Refusing to build "
                     "without the HALMET hooks; re-check patch_core.py against "
                     "the new upstream." % (op["name"], count, op["file"]))
        content = content.replace(op["find"], op["replace"], 1)
        with open(path, "w") as fh:
            fh.write(content)
        print("[patch_core] %s: applied" % op["name"])


def define_name(d):
    if isinstance(d, (tuple, list)):
        return d[0]
    return str(d).split("=", 1)[0]


def override_fw_version(env):
    """Replace extra_script.py's GWDEVVERSION default with HALMET_FW_VERSION.

    Runs after extra_script.py (extra_scripts order), so the dev<date> define
    it appends is filtered out and replaced. Mirrors its fallback exactly when
    HALMET_FW_VERSION is unset, so behavior is unchanged for plain builds.
    """
    version = os.environ.get("HALMET_FW_VERSION") or ("dev" + datetime.now().strftime("%Y%m%d"))
    defs = list(env["CPPDEFINES"])
    kept = [d for d in defs if define_name(d) != "GWDEVVERSION"]
    env["CPPDEFINES"] = kept
    env.Append(CPPDEFINES=[("GWDEVVERSION", version)])
    print("[patch_core] GWDEVVERSION=%s%s" % (version, "" if len(kept) == len(defs) else " (replaced extra_script.py default)"))


project_dir = env.subst("$PROJECT_DIR")  # noqa: F821
apply_ops(project_dir)
override_fw_version(env)
