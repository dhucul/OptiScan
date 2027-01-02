#pragma once
#include "PlayerCompatibility.h"
#include <filesystem>

// An offline, printable companion to the same text read by the GUI and
// accessibility tools. User-entered observations never change scan results.
namespace ListeningChecklist {
inline std::string Escape(const std::string& value) {
    std::string escaped;
    for (char c : value) {
        if (c=='<') escaped+="&lt;";
        else if (c=='>') escaped+="&gt;";
        else if (c=='&') escaped+="&amp;";
        else escaped+=c;
    }
    return escaped;
}
inline std::string Page(const std::string& report, const std::vector<int>& tracks,
                        const PlayerCompatibility::TrackMap& map, bool recording, bool hold,
                        bool recover, bool mismatch) {
    std::ostringstream page;
    page << R"HTML(<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OptiScan listening checklist</title>
<style>
*{box-sizing:border-box}
body{max-width:57rem;margin:1.6rem auto;padding:0 1rem;font:1rem/1.5 system-ui;color:#183443}
h1,h2{line-height:1.2;margin:0 0 .55rem}h1{font-size:1.7rem}h2{font-size:1.2rem;margin-top:1.4rem}
p{margin:.4rem 0}pre{white-space:pre-wrap;overflow-wrap:anywhere;background:#eef5f6;padding:1rem;font:inherit}
fieldset{min-width:0;margin:1rem 0;padding:.7rem 1rem 1rem;border:1px solid #94b4bb;border-radius:.5rem}
legend,output{font-weight:600}legend{padding:0 .45rem;font-size:1.15rem}
input,button,select{max-width:100%;font:inherit;padding:.4rem;margin:.25rem 0;border:1px solid #98b0ba;border-radius:.3rem}
label{display:inline-block;margin:.4rem .6rem .25rem 0}select,input:not([type=checkbox]){display:block}
button{background:#115864;color:white;border:0;padding:.55rem .9rem;cursor:pointer}
output{display:block;border-left:3px solid #147789;padding:.5rem .8rem;background:#eef7f7;margin-top:.55rem}
.map{margin:1.1rem 0;padding:1rem;background:#f4f7f8;border-radius:.5rem}
.rail{display:grid;grid-template-columns:repeat(auto-fit,minmax(max(2.2rem,7%),1fr));gap:.35rem;margin:.35rem 0 .7rem}
.rail>*{text-align:center;padding:.25rem .12rem;font-variant-numeric:tabular-nums;border-radius:.3rem;color:#536975}
.rail>*::before,.key{display:block;content:"";height:.55rem;border-radius:.17rem;background:#ccd8dd;margin:0 0 .3rem}
.rail a{font-weight:700;color:#703600;text-underline-offset:.18em}
.rail a::before,.key{background:#ec842c}
.key{display:inline-block;width:.85rem;margin:0 .4rem 0 0}
.rail a[aria-current],.rail a:hover{background:#ffedd7;box-shadow:0 0 0 2px #a5510c}
:focus-visible{outline:3px solid #026786;outline-offset:3px}
#progress,.gap{font-weight:600;color:#125966}#progress{margin:.6rem 0 0}
#scope{color:#82410d}
@media screen{fieldset.other{display:none}}
@media print{button{display:none}fieldset,.map{break-inside:avoid}.rail,.key{print-color-adjust:exact}}
</style><h1>Test track starts on your stereo</h1>
<p>OptiScan can recover timing that a regular CD player may struggle to find. Test both playback modes on the physical disc.</p>
<section class="map" aria-label="Stereo checks">
<strong><span class="key"></span>Choose a highlighted track to test</strong>
<div class="rail">)HTML";
    for (const auto& [n,mark] : map) {
        if (mark.test)
            page << "<a href=\"#track-" << n << "\" aria-label=\"Test Track " << n << "\">" << n << "</a>";
        else page << "<span>" << n << "</span>";
    }
    page << R"HTML(</div><p id="progress" aria-live="polite"></p></section>
<p id="scope" hidden>The drive report applies to the scanned disc only. Scan this disc separately to assess its audio and timing.</p>)HTML";
    for (int track : tracks) {
        const auto& mark=map.at(track);
        const bool fromStop=mark.fromStop;
        page << "<fieldset id=\"track-" << track << "\"><legend>Track " << track << "</legend>";
        if (mark.gap) {
            page << "<p class=\"gap\">";
            if (*mark.gap) page << *mark.gap << "-frame pregap";
            else page << "Zero gap confirmed";
            if (mark.advanced) page << " after advanced recovery";
            page << "</p>";
        }
        page << "<p>";
        if (fromStop) page << "Start Track " << track << " from stop";
        else page << "Play through from Track " << track-1;
        page << ", then select Track " << track << " directly from elsewhere. Compare the opening.</p>";
        for (auto label : {fromStop ? "From stop" : "Continuous", "Direct selection"})
            page << "<label>" << label << R"HTML( <select><option>Untested</option><option>Plays correctly</option>
<option>Late or clipped</option><option>Pause</option><option>Skip or dropout</option></select></label>)HTML";
        page << R"HTML(<label><input type="checkbox">Symptom repeated</label><output aria-live="polite"></output></fieldset>)HTML";
    }
    page << R"HTML(<p>Repeat a faulty start once. Compare it with verified audio if the first note sounds clipped.</p>
<h2>Listening record</h2>
<p>Download your results before changing players or discs. Changing an existing label clears the results.</p>
<label>Player or model <input id="player" required pattern=".*\S.*"></label>
<label>Disc label <input id="disc" required pattern=".*\S.*"></label>
<label>Disc tested <select id="medium"><option>Original</option><option)HTML"
         << (recording ? " selected" : "") << R"HTML(>Recorded copy</option></select></label>
<p id="profile" hidden>The Audiolab 9000CDT uses read-ahead buffering. Its ability to recover damaged timing is undocumented. Test the starts on your own player.</p>
<div><button id="save">Download listening results</button> <button onclick="print()">Print all tracks</button></div>
<section id="findings"><h2>Drive findings for this scan</h2><pre id="report">)HTML" << Escape(report) << R"HTML(</pre></section>
<script>
const rows=[...document.querySelectorAll('fieldset')], field=id=>document.getElementById(id);
const links=[...document.querySelectorAll('.rail a')];
function show(id){
 for(const row of rows)row.classList.toggle('other',row.id!==id);
 for(const link of links){
  if(link.hash==='#'+id)link.setAttribute('aria-current','true');
  else link.removeAttribute('aria-current');
 }
}
for(const link of links)link.onclick=event=>{
 event.preventDefault();
 const id=link.hash.slice(1);
 show(id);
 const panel=field(id);
 if(event.detail===0)panel.querySelector('select').focus({preventScroll:true});
 panel.scrollIntoView({block:'nearest'});
};
const linked=rows.find(row=>'#'+row.id===location.hash);
if(rows.length)show((linked || rows[0]).id);
if(linked)linked.scrollIntoView({block:'start'});
function progress(){
 const todo=[],issues=[];
 for(const row of rows){
  const n=row.id.slice(6);
  const modes=[...row.querySelectorAll('select')].map(s=>s.selectedIndex);
  if(modes.includes(0))todo.push(n);
  if(modes.some(i=>i>1))issues.push(n);
 }
 field('progress').textContent=(todo.length?'Still to test · '+todo.join(', '):'All starts tested')+
  (issues.length?'   |   Symptoms · '+issues.join(', '):'');
}
const scannedMedium=field('medium').value;
let scannedLabel=field('disc').value.trim();
const sameScan=()=>field('medium').value===scannedMedium &&
 (!scannedLabel || scannedLabel===field('disc').value.trim());
const guard=')HTML" << (mismatch ? "Validate the original image. Avoid reusing this recording as a source." :
        recover ? "Verify the audio independently before considering replacement." :
        hold ? "Keep the original. Verify uncertain timing on another drive before writing." : "")
         << R"HTML(';
function update(row) {
 const [a,b]=[...row.querySelectorAll('select')].map(x=>x.selectedIndex);
 const repeated=row.querySelector('input').checked;
 row.querySelector('output').value=(sameScan() && guard) || (!a||!b ? 'Try both modes.' :
   a===1&&b===1 ? 'Keep this disc for listening on this player.' :
   !repeated ? 'Repeat the affected start and compare with a verified extraction.' :
   a>1 ? 'Verify audio independently first. Fresh timing cannot restore lost audio.' :
   'Confirm timing on another drive and verify audio. Only then consider a listening copy, and retest it here.');
}
for (const row of rows) {
 row.onchange=event=>{
  if(event.target.tagName==='SELECT')row.querySelector('input').checked=false;
  update(row);
  progress();
 };
 update(row);
}
progress();
field('player').oninput=()=>field('profile').hidden=!/9000\s*CDT/i.test(field('player').value);
const label=()=>['player','disc','medium'].map(id=>field(id).value.trim()).join(' / ');
for(const id of ['player','disc','medium']){
 const input=field(id);
 let previous=input.value.trim();
 input.onchange=()=>{
  const value=input.value.trim();
  if(id==='disc' && !scannedLabel && field('medium').value===scannedMedium)scannedLabel=value;
  for(const row of rows){
   if(previous && previous!==value){
    for(const s of row.querySelectorAll('select'))s.selectedIndex=0;
    row.querySelector('input').checked=false;
   }
   update(row);
  }
  previous=value;
  field('scope').hidden=sameScan();
  field('findings').hidden=!sameScan();
  for(const gap of document.querySelectorAll('.gap'))gap.hidden=!sameScan();
  progress();
 };
}
field('save').onclick=()=>{
 if(!field('player').reportValidity()||!field('disc').reportValidity())return;
 let result=label()+'\n'+new Date().toISOString()+'\n';
 for(const row of rows){
  result+='\n'+row.querySelector('legend').textContent+'\n';
  for(const s of row.querySelectorAll('select'))result+=s.parentNode.firstChild.textContent+s.value+'\n';
  result+='Repeated: '+(row.querySelector('input').checked?'yes':'no')+'\n'+row.querySelector('output').value+'\n';
 }
 result+='\n'+field(sameScan()?'report':'scope').textContent;
 const a=document.createElement('a');a.href=URL.createObjectURL(new Blob([result],{type:'text/plain'}));
 a.download='OptiScan-listening-'+Date.now()+'.txt';a.click();setTimeout(()=>URL.revokeObjectURL(a.href),2000);
};
</script></html>)HTML";
    return page.str();
}

inline void Save(const std::wstring& folder, const std::string& report, const std::vector<int>& tracks,
                  const PlayerCompatibility::TrackMap& map, bool recording,
                  const PlayerCompatibility::Assessment& a, bool mismatch) try {
    if (tracks.empty() || folder.empty()) return;
    const auto content=Page(report,tracks,map,recording,a.copy==PlayerCompatibility::Copy::Hold ||
        a.copy==PlayerCompatibility::Copy::Mixed,a.replace || a.testAudio,mismatch);
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    const auto stamp=(static_cast<unsigned long long>(now.dwHighDateTime)<<32)|now.dwLowDateTime;
    const auto file=std::filesystem::path(folder)/(L"Listening-"+std::to_wstring(stamp)+L".html");
    HANDLE output=CreateFileW(file.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (output!=INVALID_HANDLE_VALUE) {
        DWORD written=0;
        const bool ok=WriteFile(output,content.data(),DWORD(content.size()),&written,nullptr) &&
            written==content.size();
        if (CloseHandle(output) && ok) {
            std::wcout << L"Optional stereo checklist: " << file.native() << std::endl;
            return;
        }
    }
    std::cout << "Could not save the optional listening checklist. Use the track list above.\n";
} catch (const std::exception&) {
    // Export is optional. Never turn a completed read or write into a failure.
    std::cout << "Could not generate the optional listening checklist. Use the track list above.\n";
}
}
