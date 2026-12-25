// Inline mobile web UI served by flo-plugin-phone.
// Zero external dependencies, Omarchy palette inherited from Flo, pure
// textContent DOM rendering (zero HTML interpolation of filenames), iOS Safari
// photo/file pickers, sequential XHR PUT upload queue, and Phone->Flo text box.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace flo_phone {

struct PageTheme {
    std::string bg = "#1a1b26";
    std::string fg = "#c0caf5";
    std::string muted = "#787c99";
    std::string accent = "#7aa2f7";
    std::string card = "#24283b";
    std::string error = "#f7768e";
};

struct PageItem {
    int index = 0;
    std::string name;
    uint64_t size = 0;
    bool is_zip = false;
};

inline std::string safe_hex(const std::string &in, const char *fallback) {
    if (in.size() != 7 || in[0] != '#')
        return fallback;
    for (size_t i = 1; i < 7; ++i) {
        const char c = in[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok)
            return fallback;
    }
    return in;
}

inline std::string js_escape_json(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '<': out += "\\u003c"; break;
        case '>': out += "\\u003e"; break;
        case '&': out += "\\u0026"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(char(c));
            }
        }
    }
    return out;
}

inline std::string render_phone_page(const std::string &token, const std::string &host_label,
                                     const std::string &dest_label, const std::string &dest_reason,
                                     bool can_receive, bool has_zip, const std::vector<PageItem> &items,
                                     const PageTheme &theme) {
    const std::string bg = safe_hex(theme.bg, "#1a1b26");
    const std::string fg = safe_hex(theme.fg, "#c0caf5");
    const std::string muted = safe_hex(theme.muted, "#787c99");
    const std::string accent = safe_hex(theme.accent, "#7aa2f7");
    const std::string card = safe_hex(theme.card, "#24283b");
    const std::string err = safe_hex(theme.error, "#f7768e");

    std::string cfg = "{\"token\":\"" + js_escape_json(token) + "\",\"host\":\"" + js_escape_json(host_label) +
                      "\",\"dest\":\"" + js_escape_json(dest_label) + "\",\"destReason\":\"" +
                      js_escape_json(dest_reason) + "\",\"canReceive\":" + (can_receive ? "true" : "false") +
                      ",\"hasZip\":" + (has_zip ? "true" : "false") + ",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i)
            cfg.push_back(',');
        cfg += "{\"idx\":" + std::to_string(items[i].index) + ",\"name\":\"" + js_escape_json(items[i].name) +
               "\",\"size\":" + std::to_string(items[i].size) + ",\"zip\":" + (items[i].is_zip ? "true" : "false") +
               "}";
    }
    cfg += "]}";

    std::string html;
    html.reserve(8192);
    html += "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">"
            "<title>Flo Phone Transfer</title><style>"
            ":root{--bg:" + bg + ";--fg:" + fg + ";--muted:" + muted + ";--accent:" + accent + ";--card:" + card +
            ";--err:" + err + ";}"
            "*{box-sizing:border-box}"
            "body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 -apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;padding:16px 14px 42px}"
            ".wrap{max-width:560px;margin:0 auto}"
            "header{margin-bottom:16px}"
            "h1{font-size:20px;margin:0 0 2px;font-weight:700;letter-spacing:-.01em}"
            ".sub{color:var(--muted);font-size:13px}"
            ".card{background:var(--card);border:1px solid rgba(255,255,255,.08);border-radius:12px;padding:14px;margin-bottom:14px}"
            "h2{font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:var(--muted);margin:0 0 10px}"
            ".item{display:flex;align-items:center;gap:10px;padding:9px 0;border-top:1px solid rgba(255,255,255,.06)}"
            ".item:first-of-type{border-top:none;padding-top:2px}"
            ".meta{flex:1;min-width:0}"
            ".name{font-weight:600;word-break:break-word}"
            ".size{font-size:12px;color:var(--muted)}"
            ".btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;background:var(--accent);color:var(--bg);"
            "border:none;border-radius:8px;padding:9px 14px;font-weight:600;font-size:14px;text-decoration:none;cursor:pointer;white-space:nowrap}"
            ".btn.sec{background:rgba(255,255,255,.1);color:var(--fg)}"
            ".btn:disabled{opacity:.45;cursor:default}"
            ".pickers{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin:8px 0 6px}"
            ".pick{position:relative;overflow:hidden;display:flex;align-items:center;justify-content:center;padding:13px 10px;"
            "border-radius:10px;background:var(--accent);color:var(--bg);font-weight:700;text-align:center;cursor:pointer}"
            ".pick.alt{background:rgba(255,255,255,.1);color:var(--fg)}"
            ".pick input{position:absolute;left:-9999px;width:1px;height:1px;opacity:0}"
            ".drop{border:1.5px dashed rgba(255,255,255,.18);border-radius:10px;padding:10px;text-align:center;font-size:12px;color:var(--muted);margin-top:8px}"
            ".drop.over{border-color:var(--accent);color:var(--fg)}"
            ".row{margin-top:10px}"
            ".bar{height:6px;background:rgba(255,255,255,.1);border-radius:999px;overflow:hidden;margin-top:5px}"
            ".bar>i{display:block;height:100%;width:0;background:var(--accent);transition:width .1s linear}"
            ".st{font-size:12px;color:var(--muted);margin-top:4px}"
            ".st.err{color:var(--err)}"
            "textarea{width:100%;min-height:72px;background:var(--bg);color:var(--fg);border:1px solid rgba(255,255,255,.14);"
            "border-radius:8px;padding:10px;font:inherit;resize:vertical}"
            ".foot{text-align:center;color:var(--muted);font-size:12px;margin-top:14px}"
            ".hide{display:none}"
            "</style></head><body><div class=\"wrap\">"
            "<header><h1 id=\"title\">Flo Phone Transfer</h1><div class=\"sub\" id=\"sub\"></div></header>"
            "<section class=\"card hide\" id=\"dlCard\"><h2>From computer</h2><div id=\"dlList\"></div>"
            "<div style=\"margin-top:10px\" class=\"hide\" id=\"zipWrap\"><a class=\"btn\" id=\"zipBtn\">Download all (.zip)</a></div></section>"
            "<section class=\"card\" id=\"upCard\"><h2>Send to computer</h2><div class=\"sub\" id=\"destInfo\"></div>"
            "<div id=\"upControls\">"
            "<div class=\"pickers\">"
            "<label class=\"pick\">Photos &amp; Videos<input id=\"pickMedia\" type=\"file\" accept=\"image/*,video/*\" multiple></label>"
            "<label class=\"pick alt\">Files<input id=\"pickFiles\" type=\"file\" multiple></label>"
            "</div>"
            "<div class=\"drop\" id=\"dropZone\">Keep this screen open while uploading. Drop files here on desktop.</div>"
            "<div class=\"st\" id=\"prepNote\"></div>"
            "<div id=\"upQueue\"></div>"
            "</div></section>"
            "<section class=\"card\" id=\"txtCard\"><h2>Send link or note</h2>"
            "<textarea id=\"txtBox\" placeholder=\"Paste a URL or note to send to Flo...\"></textarea>"
            "<div style=\"display:flex;align-items:center;justify-content:space-between;margin-top:8px;gap:10px\">"
            "<span class=\"st\" id=\"txtStatus\"></span>"
            "<button class=\"btn\" id=\"txtBtn\" type=\"button\">Send to Flo</button></div></section>"
            "<div class=\"foot\">Local network only (plain HTTP). Session ends when Flo closes this window.</div>"
            "</div><script>(function(){"
            "const C=" + cfg + ";"
            "const $=id=>document.getElementById(id);"
            "const fmt=b=>{if(b>=1073741824)return(b/1073741824).toFixed(1)+' GB';"
            "if(b>=1048576)return(b/1048576).toFixed(1)+' MB';"
            "if(b>=1024)return Math.round(b/1024)+' KB';return b+' B';};"
            "$('sub').textContent=C.host?('Connected to '+C.host):'Connected to Flo';"
            "if(C.items.length>0){"
            "$('dlCard').classList.remove('hide');"
            "const list=$('dlList');"
            "C.items.forEach(it=>{"
            "const row=document.createElement('div');row.className='item';"
            "const meta=document.createElement('div');meta.className='meta';"
            "const nm=document.createElement('div');nm.className='name';nm.textContent=it.name;"
            "const sz=document.createElement('div');sz.className='size';sz.textContent=fmt(it.size);"
            "meta.appendChild(nm);meta.appendChild(sz);"
            "const a=document.createElement('a');a.className='btn';a.textContent='Download';"
            "a.href=it.zip?('/zip/'+C.token):('/d/'+C.token+'/'+it.idx);"
            "row.appendChild(meta);row.appendChild(a);list.appendChild(row);});"
            "if(C.hasZip){$('zipWrap').classList.remove('hide');$('zipBtn').href='/zip/'+C.token;}"
            "}"
            "if(!C.canReceive){"
            "$('destInfo').textContent=C.destReason||'Receiving is disabled for this folder.';"
            "$('upControls').classList.add('hide');"
            "}else{"
            "$('destInfo').textContent=C.dest?('Saving into '+C.dest):'Ready to receive files.';"
            "const queue=[];let busy=false;"
            "const enqueue=files=>{"
            "if(!files||!files.length)return;"
            "$('prepNote').textContent='Preparing '+files.length+(files.length===1?' item...':' items...');"
            "for(let i=0;i<files.length;i++){"
            "const f=files[i];"
            "const row=document.createElement('div');row.className='row';"
            "const top=document.createElement('div');top.style.display='flex';top.style.justifyContent='space-between';top.style.gap='8px';"
            "const nm=document.createElement('span');nm.className='name';nm.textContent=f.name||'upload.bin';"
            "const pct=document.createElement('span');pct.className='size';pct.textContent='Queued';"
            "top.appendChild(nm);top.appendChild(pct);"
            "const bar=document.createElement('div');bar.className='bar';const fill=document.createElement('i');bar.appendChild(fill);"
            "const st=document.createElement('div');st.className='st';"
            "row.appendChild(top);row.appendChild(bar);row.appendChild(st);$('upQueue').prepend(row);"
            "queue.push({f,pct,fill,st});}"
            "setTimeout(()=>{$('prepNote').textContent='';pump();},20);};"
            "const pump=()=>{"
            "if(busy||!queue.length)return;busy=true;const job=queue.shift();"
            "const xhr=new XMLHttpRequest();"
            "xhr.open('PUT','/u/'+C.token,true);"
            "xhr.setRequestHeader('X-Filename',encodeURIComponent(job.f.name||'upload.bin'));"
            "xhr.setRequestHeader('Content-Type','application/octet-stream');"
            "xhr.upload.onprogress=e=>{if(e.lengthComputable&&e.total>0){const p=Math.round(e.loaded*100/e.total);"
            "job.fill.style.width=p+'%';job.pct.textContent=p+'% ('+fmt(e.loaded)+')';}};"
            "xhr.onload=()=>{busy=false;if(xhr.status>=200&&xhr.status<300){job.fill.style.width='100%';job.pct.textContent='Saved';job.st.textContent=xhr.responseText||'Done';}"
            "else{job.pct.textContent='Failed';job.st.className='st err';job.st.textContent=xhr.responseText||('HTTP '+xhr.status);}pump();};"
            "xhr.onerror=()=>{busy=false;job.pct.textContent='Error';job.st.className='st err';job.st.textContent='Connection interrupted';pump();};"
            "xhr.send(job.f);};"
            "$('pickMedia').addEventListener('change',e=>{enqueue(e.target.files);e.target.value='';});"
            "$('pickFiles').addEventListener('change',e=>{enqueue(e.target.files);e.target.value='';});"
            "const dz=$('dropZone');"
            "dz.addEventListener('dragover',e=>{e.preventDefault();dz.classList.add('over');});"
            "dz.addEventListener('dragleave',()=>dz.classList.remove('over'));"
            "dz.addEventListener('drop',e=>{e.preventDefault();dz.classList.remove('over');enqueue(e.dataTransfer.files);});"
            "}"
            "$('txtBtn').addEventListener('click',()=>{"
            "const v=$('txtBox').value;if(!v.trim())return;"
            "$('txtBtn').disabled=true;$('txtStatus').textContent='Sending...';"
            "const x=new XMLHttpRequest();x.open('POST','/t/'+C.token+'/text',true);"
            "x.setRequestHeader('Content-Type','text/plain; charset=utf-8');"
            "x.onload=()=>{$('txtBtn').disabled=false;if(x.status>=200&&x.status<300){$('txtStatus').textContent='Sent to Flo';$('txtBox').value='';}"
            "else{$('txtStatus').textContent=x.responseText||('HTTP '+x.status);}};"
            "x.onerror=()=>{$('txtBtn').disabled=false;$('txtStatus').textContent='Send failed';};"
            "x.send(v);});"
            "})();</script></body></html>";
    return html;
}

} // namespace flo_phone
