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
                        bool recording, bool hold, bool recover, bool mismatch) {
    std::ostringstream page;
    page << R"HTML(<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OptiScan listening checklist</title>
<style>
body{max-width:60rem;margin:2rem auto;padding:0 1rem;font:1rem/1.5 system-ui;color:#142e3c}
h1{line-height:1.2}pre{white-space:pre-wrap;background:#eef5f6;padding:1rem;font:inherit}
fieldset{margin:1rem 0;border:1px solid #94b4bb;border-radius:.4rem}legend,output{font-weight:600}
input,button,select{font:inherit;padding:.4rem;margin:.25rem}label{display:inline-block}
button{background:#115864;color:white;border:0;border-radius:.3rem}output{display:block}
@media print{button{display:none}fieldset{break-inside:avoid}}
</style><h1>Test track starts on your stereo</h1>
<p>Play through each transition, then select the track directly from elsewhere. Start Track 1 from stop.
Repeat a faulty start once. Compare against verified audio if the first note sounds clipped.
Use a separate sheet for each physical disc and player.</p>
<label>Player or model <input id="player" required pattern=".*\S.*"></label>
<label>Disc label <input id="disc" required pattern=".*\S.*"></label>
<label>Disc tested <select id="medium"><option>Original</option><option)HTML"
         << (recording ? " selected" : "") << R"HTML(>Recorded copy</option></select></label>
<p id="profile" hidden>The Audiolab 9000CDT uses read-ahead buffering. Its ability to recover damaged timing is undocumented. Test the starts on your own player.</p>
<p>Record only what you hear. Download your results before changing players or discs.</p>)HTML";
    for (int track : tracks) {
        page << "<fieldset><legend>Track " << track << "</legend>";
        for (auto label : {track==1 ? "From stop" : "Continuous", "Direct selection"})
            page << "<label>" << label << R"HTML( <select><option>Untested</option><option>Plays correctly</option>
<option>Late or clipped</option><option>Pause</option><option>Skip or dropout</option></select></label>)HTML";
        page << R"HTML(<label><input type="checkbox">Symptom repeated</label><output aria-live="polite"></output></fieldset>)HTML";
    }
    page << R"HTML(<button id="save">Download listening results</button> <button onclick="print()">Print</button>
<p id="scope" hidden>The drive report applies to the scanned disc only. Scan this disc separately to assess its audio and timing.</p>
<section id="findings"><h2>Drive findings for this scan</h2><pre id="report">)HTML" << Escape(report) << R"HTML(</pre></section>
<script>
const rows=[...document.querySelectorAll('fieldset')], field=id=>document.getElementById(id);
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
 };
 update(row);
}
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
                 bool recording, const PlayerCompatibility::Assessment& a, bool mismatch) try {
    if (tracks.empty() || folder.empty()) return;
    const auto content=Page(report,tracks,recording,a.copy==PlayerCompatibility::Copy::Hold ||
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
