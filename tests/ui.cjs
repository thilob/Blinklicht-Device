// Erzeugt eine lokale Testseite mit der echten Oberfläche und simuliertem ESP32.
const fs = require("node:fs");
const html = fs.readFileSync("data/index.html", "utf8");
const app = fs.readFileSync("data/app.js", "utf8");
const css = fs.readFileSync("data/style.css", "utf8");
const mocks = `
const calls = [];
const config = {
  wifi:{enabled:true,mode:"sta",ap:{ssid:"AP"},sta:{ssid:"Test",hasPassword:true}},
  groups:[{id:0,name:"Demo",enabled:true,inverted:true}],
  patterns:[0,1,2].map(id=>({id,name:"Muster "+id,steps:[{duration_ms:30,level:255,fade:false}]})),
  lights:[{pin:18,channel:0,patternIndex:2,patternId:2,groupId:0}]
};
window.fetch=async (url,options={})=>{
  calls.push({url,options});
  let data = url==="/api/config" ? config :
    url==="/api/sysinfo" ? {wifi_runtime:"sta",output_pins:[18,19],max_ledc_channels:6} :
    url==="/api/pwm" ? {...(options.body?JSON.parse(options.body):{mode:"stop"}),remaining_ms:30000,outputs:[{pin:18,level:255,brightness:0,activeLow:true,duty:256}]} : {};
  return {ok:true,json:async()=>structuredClone(data)};
};
window.confirm=()=>true;
window.onerror=msg=>document.body.dataset.result=msg;
`;
const checks = `
(async()=>{
  const tick=()=>new Promise(resolve=>setTimeout(resolve,10));
  await tick();
  const check=(v,name)=>{if(!v)throw Error(name)};
  check(calls.length===2,"initial requests");
  check(document.querySelectorAll("#pat-list canvas").length===3,"preview");
  check(cycleSummary({steps:[{duration_ms:0,level:255}]}).includes("kein zeitlicher Wechsel"),"constant pattern");
  openPatternModal(0);
  const editor = document.querySelector("#entity-modal-body");
  const duration = () => editor.querySelector("output").textContent;
  const editNumber = (input, value) => {
    input.value = value;
    input.dispatchEvent(new Event("input", {bubbles:true}));
  };
  check(duration().includes("30 ms"),"initial pattern duration");
  editor.querySelector(".section-header button").click();
  check(duration().includes("130 ms"),"added dark step");
  editNumber(editor.querySelector(".tbl-row input"),40);
  check(duration().includes("140 ms"),"edited step duration");
  editor.querySelector(".step-actions button:nth-child(2)").click();
  check(editor.querySelector(".tbl-row input").value==="100","move step");
  closeEntityModal();
  state.patterns[1].steps.push({duration_ms:200,level:0,fade:false});
  openLightModal(0);
  check(duration().includes("30 ms"),"inactive extra pause");
  const select = editor.querySelectorAll("select")[2];
  select.value="1";
  select.dispatchEvent(new Event("change"));
  check(duration().includes("230 ms"),"changed pattern");
  const [pause,phase] = editor.querySelectorAll("input[type=number]");
  editNumber(pause,50);
  editNumber(phase,100);
  check(duration().includes("280 ms") && duration().includes("50 ms Zusatzpause"),"pause without phase");
  editNumber(pause,65535);
  check(duration().includes("65565 ms") && duration().includes("begrenzt"),"last step limit");
  closeEntityModal();
  check(!removePattern(2),"in use");
  check(removePattern(1),"unused");
  check(state.lights[0].patternIndex===1,"index update");
  state.wifi.sta.password="test-secret";
  const backup=buildBackupPayload();
  check(!JSON.stringify(backup).includes("test-secret"),"no secrets");
  check(backup.config.lights[0].patternId===2,"stable ID");
  backup.config.patterns.reverse();
  const restored=normalizeImportedConfig(backup);
  check(restored.config.lights[0].patternIndex===0,"ID import");
  delete backup.config.lights[0].patternId;
  delete backup.config.groups[0].inverted;
  check(!normalizeImportedConfig(backup).config.groups[0].inverted,"legacy group");
  openGroupModal(0);
  check(document.querySelector("#entity-modal-body select:last-of-type"),"group editor");
  closeEntityModal();
  await persistGroupToggle(0,false);
  check(calls.length===3 && calls[2].url==="/api/group","single toggle");
  await saveConfigOnly();
  check(!calls[3].options.body.includes("wifi"),"logic only");
  check($("#dirty").hidden,"save");
  document.querySelector("[data-tab=pwm]").click();
  await tick();
  check(pwmPin.options.length===1,"PWM pins");
  check($("#pwm-readings").textContent.includes("HIGH 256/256") && $("#pwm-readings progress").value===0,"Active Low off");
  pwmLevel.value="32";pwmLevel.oninput();
  $("#pwm-invert").checked=true;
  for(const id of ["set","fade","off","on","stop"]){$("#pwm-"+id).click();await tick();}
  const cmds = calls.filter(c=>c.url==="/api/pwm"&&c.options.body).map(c=>JSON.parse(c.options.body));
  check(cmds[0].pin===18 && cmds[0].inverted && cmds[0].level===32,"PWM control");
  check(cmds[1].mode==="fade" && cmds[2].level===0 && cmds[3].level===255 && cmds[4].mode==="stop","PWM modes");
  document.querySelector("[data-tab=status]").click();
  document.body.dataset.result="PASS";
})().catch(err=>document.body.dataset.result=err.message);
`;
fs.mkdirSync(".pio",{recursive:true});
fs.writeFileSync(".pio/ui-test.html",html
  .replace('<link rel="stylesheet" href="style.css">',()=>"<style>"+css+"</style>")
  .replace('<script src="app.js"></script>',()=>"<script>"+mocks+app+checks+"</script>"));
