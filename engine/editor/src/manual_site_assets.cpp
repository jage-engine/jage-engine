// The documentation portal's stylesheet and script (manual 14, "The documentation portal").
#include "manual_site_assets.hpp"

namespace jage::editor::manual_site {
namespace {

constexpr std::string_view kStylesheet =
    R"css(:root{--bg:#1a1d21;--bg-1:#22262b;--bg-2:#2a2f35;--bg-3:#2d3238;--line:#33383f;--line-strong:#434a53;--fg:#d7dade;--fg-dim:#969da6;--fg-strong:#f2f3f5;--accent:#4d9fff;--warning:#e0c060;--ok:#5fbf72;--side:288px;--toc:248px;--top:54px;--shadow:rgba(0,0,0,.4);color-scheme:dark}
*{box-sizing:border-box}
html{scroll-padding-top:calc(var(--top) + 18px)}
body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.7 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,"Noto Sans",Helvetica,Arial,sans-serif;-webkit-font-smoothing:antialiased;text-rendering:optimizeLegibility}
.topbar{position:sticky;top:0;z-index:20;height:var(--top);display:flex;align-items:center;gap:12px;padding:0 20px;background:var(--bg-1);border-bottom:1px solid var(--line)}
.brand{font-weight:750;color:var(--fg-strong);text-decoration:none;font-size:18px;letter-spacing:.2px}
.brand span{color:var(--accent);font-weight:600;margin-left:6px}
.spacer{flex:1}
.icon-button{background:none;border:1px solid var(--line-strong);color:var(--fg-dim);border-radius:7px;height:32px;padding:0 12px;font:inherit;font-size:13px;cursor:pointer}
.icon-button:hover{color:var(--fg-strong);border-color:var(--fg-dim)}
.menu-toggle{display:none}
.layout{display:grid;grid-template-columns:var(--side) minmax(0,1fr) var(--toc);min-height:calc(100vh - var(--top))}
.sidebar{position:sticky;top:var(--top);height:calc(100vh - var(--top));overflow-y:auto;padding:18px 12px 40px;border-right:1px solid var(--line);background:var(--bg-1);font-size:14px}
.search{position:relative;margin:0 0 14px}
.search-input{width:100%;height:36px;padding:0 12px;border-radius:8px;border:1px solid var(--line-strong);background:var(--bg);color:var(--fg);font:inherit;font-size:14px}
.search-input:focus{outline:2px solid var(--accent);outline-offset:-1px}
.results{position:absolute;left:0;right:0;top:42px;z-index:30;margin:0;padding:6px;list-style:none;max-height:65vh;overflow-y:auto;background:var(--bg-2);border:1px solid var(--line-strong);border-radius:10px;box-shadow:0 16px 40px var(--shadow)}
.results[hidden]{display:none}
.results li{margin:0}
.sidebar .results a{display:block;padding:7px 10px;border-radius:6px;text-decoration:none;color:var(--fg)}
.sidebar .results a:hover,.sidebar .results li.sel a{background:var(--bg-3)}
.r-title{display:block;color:var(--fg-strong);font-weight:600;line-height:1.35}
.r-meta{display:block;font-size:12px;color:var(--fg-dim);line-height:1.35;margin-top:2px}
.results .empty{padding:8px 10px;color:var(--fg-dim)}
.sidebar ul{list-style:none;margin:0;padding:0}
.sidebar li{margin:1px 0}
.home-link{margin-bottom:10px}
.sidebar details{margin:0 0 12px}
.sidebar summary{cursor:pointer;list-style:none;padding:5px 8px;font-size:12px;font-weight:700;text-transform:uppercase;letter-spacing:.7px;color:var(--fg-dim);border-radius:6px;user-select:none}
.sidebar summary:hover{color:var(--fg-strong)}
.sidebar summary::-webkit-details-marker{display:none}
.sidebar summary::before{content:"\25B8";display:inline-block;width:14px;transition:transform .15s}
.sidebar details[open]>summary::before{transform:rotate(90deg)}
.nav-list a{display:flex;gap:8px;padding:5px 10px;border-radius:7px;color:var(--fg);text-decoration:none;line-height:1.4}
.sidebar details .nav-list a{padding-left:22px}
.nav-list a:hover{background:var(--bg-2);color:var(--fg-strong)}
.nav-list a[aria-current]{background:color-mix(in srgb,var(--accent) 20%,transparent);color:var(--fg-strong);font-weight:600}
.num{color:var(--fg-dim);font-variant-numeric:tabular-nums;min-width:20px}
.content{min-width:0;padding:36px 56px 72px}
article,.crumb,.pager{max-width:780px;margin-left:auto;margin-right:auto}
.crumb{margin-bottom:10px;font-size:12px;color:var(--accent);text-transform:uppercase;letter-spacing:.8px;font-weight:700}
h1,h2,h3,h4,h5,h6{color:var(--fg-strong);line-height:1.25;margin:1.7em 0 .6em;font-weight:680}
h1{font-size:36px;margin-top:0;letter-spacing:-.4px}
h2{font-size:25px;padding-bottom:8px;border-bottom:1px solid var(--line)}
h3{font-size:19px}
h4{font-size:16px}
p,ul,ol{margin:0 0 1.05em}
li{margin:.3em 0}
li>p{margin:0 0 .5em}
a{color:var(--accent);text-underline-offset:3px;text-decoration-thickness:1px}
strong{color:var(--fg-strong)}
code{font:.875em/1.5 ui-monospace,"SF Mono",Menlo,Consolas,"DejaVu Sans Mono",monospace;background:var(--bg-2);border:1px solid var(--line);border-radius:5px;padding:1px 5px}
pre{position:relative;background:var(--bg-1);border:1px solid var(--line);border-radius:10px;padding:16px 18px;overflow-x:auto;line-height:1.55;margin:0 0 1.2em}
pre code{background:none;border:none;padding:0;font-size:13.5px}
.copy{position:absolute;top:8px;right:8px;opacity:0;transition:opacity .15s;background:var(--bg-3);color:var(--fg);border:1px solid var(--line-strong);border-radius:6px;font:12px/1 -apple-system,"Segoe UI",sans-serif;padding:6px 9px;cursor:pointer}
pre:hover .copy,.copy:focus{opacity:1}
article img{max-width:100%;height:auto;vertical-align:middle;border:1px solid var(--line-strong);border-radius:8px}
table{border-collapse:collapse;margin:16px 0 20px;display:block;overflow-x:auto;font-size:14px;line-height:1.5}
th,td{border:1px solid var(--line-strong);padding:7px 11px;vertical-align:top;text-align:left}
th{background:var(--bg-2);color:var(--fg-strong)}
blockquote{margin:18px 0;padding:12px 18px;border-left:3px solid var(--line-strong);background:var(--bg-1);border-radius:0 10px 10px 0}
blockquote>:last-child{margin-bottom:0}
.callout{border-left-color:var(--accent);background:color-mix(in srgb,var(--accent) 10%,var(--bg))}
.callout-title{font-weight:750;color:var(--accent);margin:0 0 4px;font-size:12px;text-transform:uppercase;letter-spacing:.8px}
.callout-tip{border-left-color:var(--ok);background:color-mix(in srgb,var(--ok) 10%,var(--bg))}
.callout-tip .callout-title{color:var(--ok)}
.callout-warning{border-left-color:var(--warning);background:color-mix(in srgb,var(--warning) 10%,var(--bg))}
.callout-warning .callout-title{color:var(--warning)}
.meta{display:flex;gap:8px;flex-wrap:wrap;margin:-6px 0 26px;font-size:13px;color:var(--fg-dim)}
.pill{border:1px solid var(--line-strong);border-radius:999px;padding:2px 12px}
article{counter-reset:step}
.step{counter-increment:step;margin:26px 0;padding:6px 26px 10px;border:1px solid var(--line);border-radius:14px;background:var(--bg-1)}
.step>h2{border-bottom:none;margin:18px 0 12px;font-size:21px}
.lead{font-size:19px;line-height:1.6;color:var(--fg-dim);margin-bottom:30px}
.api-path{margin:-4px 0 10px;font-size:13px;color:var(--fg-dim)}
.api-members{margin:8px 0 26px;border-left:2px solid var(--line);padding-left:16px}
.api-members dt{margin-top:14px;display:flex;gap:10px;align-items:baseline;flex-wrap:wrap}
.api-members dd{margin:4px 0 0;color:var(--fg)}
.api-kind{font-size:11px;text-transform:uppercase;letter-spacing:.8px;color:var(--fg-dim)}
.api-params{margin:6px 0 0;padding-left:20px}
.api-returns{margin:6px 0 0}
.cards{display:grid;grid-template-columns:repeat(auto-fill,minmax(230px,1fr));gap:16px;margin:14px 0 30px}
.card{display:flex;flex-direction:column;gap:6px;padding:18px 20px;border:1px solid var(--line);border-radius:14px;background:var(--bg-1);text-decoration:none;color:var(--fg);transition:border-color .15s,transform .15s}
.card:hover{border-color:var(--accent);transform:translateY(-2px)}
.card-kicker{font-size:12px;color:var(--accent);text-transform:uppercase;letter-spacing:.6px;font-weight:700}
.card-title{font-size:18px;font-weight:680;color:var(--fg-strong);line-height:1.3}
.card-text{font-size:14px;color:var(--fg-dim);line-height:1.55}
.pager{margin-top:56px;display:grid;grid-template-columns:1fr 1fr;gap:16px}
.pager a{display:block;padding:14px 18px;border:1px solid var(--line);border-radius:12px;text-decoration:none;color:var(--fg-strong);font-weight:600;line-height:1.4}
.pager a:hover{border-color:var(--accent)}
.pager span{display:block;font-size:12px;color:var(--fg-dim);text-transform:uppercase;letter-spacing:.6px;font-weight:600;margin-bottom:2px}
.pager .next{text-align:right;grid-column:2}
.portal-footer{max-width:780px;margin:40px auto 0;padding-top:16px;border-top:1px solid var(--line);font-size:13px;color:var(--fg-dim)}
.toc{position:sticky;top:var(--top);height:calc(100vh - var(--top));overflow-y:auto;padding:36px 18px 36px 6px;font-size:13px}
.toc p{margin:0 0 10px;font-weight:700;text-transform:uppercase;letter-spacing:.7px;font-size:12px;color:var(--fg-dim)}
.toc ul{list-style:none;margin:0;padding:0;border-left:1px solid var(--line)}
.toc li{margin:0}
.toc a{display:block;padding:4px 12px;color:var(--fg-dim);text-decoration:none;line-height:1.4;margin-left:-1px;border-left:2px solid transparent}
.toc a.l3{padding-left:24px}
.toc a:hover{color:var(--fg-strong)}
.toc a.active{color:var(--accent);border-left-color:var(--accent)}
@media (max-width:1240px){.layout{grid-template-columns:var(--side) minmax(0,1fr)}.toc{display:none}}
@media (max-width:860px){.layout{display:block}.menu-toggle{display:inline-block}.sidebar{display:none;position:fixed;top:var(--top);left:0;right:0;bottom:0;height:auto;z-index:25;border-right:none}.nav-open .sidebar{display:block}.content{padding:24px 18px 56px}h1{font-size:30px}}
@media print{.topbar,.sidebar,.toc,.pager,.copy{display:none}.layout{display:block}}
)css"
    R"css(@media (prefers-color-scheme: light){:root:not([data-theme=dark]){--bg:#ffffff;--bg-1:#f6f8fa;--bg-2:#eef1f4;--bg-3:#e3e8ee;--line:#e1e5ea;--line-strong:#ccd3db;--fg:#24292f;--fg-dim:#5c6670;--fg-strong:#0f1419;--accent:#0b66d0;--warning:#9a6700;--ok:#1a7f37;--shadow:rgba(20,30,45,.16);color-scheme:light}}
:root[data-theme=light]{--bg:#ffffff;--bg-1:#f6f8fa;--bg-2:#eef1f4;--bg-3:#e3e8ee;--line:#e1e5ea;--line-strong:#ccd3db;--fg:#24292f;--fg-dim:#5c6670;--fg-strong:#0f1419;--accent:#0b66d0;--warning:#9a6700;--ok:#1a7f37;--shadow:rgba(20,30,45,.16);color-scheme:light}
)css";

constexpr std::string_view kScript =
    R"js((function(){
var d=document,root=d.documentElement;
var theme=d.querySelector(".theme-toggle");
if(theme)theme.addEventListener("click",function(){
var cur=root.getAttribute("data-theme")||(window.matchMedia&&matchMedia("(prefers-color-scheme: light)").matches?"light":"dark");
var t=cur==="light"?"dark":"light";root.setAttribute("data-theme",t);try{localStorage.setItem("jage-theme",t)}catch(e){}});
var menu=d.querySelector(".menu-toggle");
if(menu)menu.addEventListener("click",function(){d.body.classList.toggle("nav-open")});
function fallback(t){var a=d.createElement("textarea");a.value=t;a.style.position="fixed";a.style.opacity="0";d.body.appendChild(a);a.select();try{d.execCommand("copy")}catch(e){}d.body.removeChild(a)}
Array.prototype.forEach.call(d.querySelectorAll("pre"),function(pre){
var b=d.createElement("button");b.className="copy";b.type="button";b.textContent="Copy";
b.addEventListener("click",function(){var c=pre.querySelector("code"),t=(c||pre).innerText;
function done(){b.textContent="Copied";setTimeout(function(){b.textContent="Copy"},1400)}
if(navigator.clipboard&&window.isSecureContext)navigator.clipboard.writeText(t).then(done,function(){fallback(t);done()});else{fallback(t);done()}});
pre.appendChild(b)});
var input=d.querySelector(".search-input"),list=d.querySelector(".results"),data=window.JAGE_SEARCH||[],sel=-1;
function rows(){return list?list.querySelectorAll("li a"):[]}
function mark(i){var r=rows();Array.prototype.forEach.call(list.children,function(li){li.classList.remove("sel")});if(i>=0&&i<r.length){r[i].parentNode.classList.add("sel");r[i].scrollIntoView({block:"nearest"})}sel=i}
function run(){
var q=input.value.trim().toLowerCase();list.innerHTML="";sel=-1;
if(!q){list.hidden=true;return}
var words=q.split(/\s+/),hits=[];
for(var i=0;i<data.length;i++){var e=data[i],title=e[0].toLowerCase(),head=e[2].toLowerCase(),hay=title+" "+head,ok=true;
for(var w=0;w<words.length;w++)if(hay.indexOf(words[w])<0){ok=false;break}
if(!ok)continue;var own=head||title,score=own.indexOf(q)===0?0:own.indexOf(q)>=0?1:2;if(!head)score-=0.5;if(e[4]==="Getting started"||e[4]==="User guide")score-=0.75;hits.push([score,i])}
hits.sort(function(a,b){return a[0]-b[0]||a[1]-b[1]});hits=hits.slice(0,50);
if(!hits.length){var li=d.createElement("li");li.className="empty";li.textContent="No page or heading matches.";list.appendChild(li)}
hits.forEach(function(h){var e=data[h[1]],li=d.createElement("li"),a=d.createElement("a");a.href=e[1]+(e[3]?"#"+e[3]:"");
var t=d.createElement("span");t.className="r-title";t.textContent=e[2]||e[0];
var m=d.createElement("span");m.className="r-meta";m.textContent=e[2]?e[4]+" · "+e[0]:e[4];
a.appendChild(t);a.appendChild(m);li.appendChild(a);list.appendChild(li)});
list.hidden=false}
if(input&&list){
input.addEventListener("input",run);input.addEventListener("focus",function(){if(input.value)run()});
input.addEventListener("keydown",function(ev){var r=rows();
if(ev.key==="ArrowDown"){ev.preventDefault();mark(Math.min(sel+1,r.length-1))}
else if(ev.key==="ArrowUp"){ev.preventDefault();mark(Math.max(sel-1,0))}
else if(ev.key==="Enter"){var a=r[sel<0?0:sel];if(a){ev.preventDefault();location.href=a.href}}
else if(ev.key==="Escape"){input.value="";list.hidden=true;input.blur()}});
d.addEventListener("click",function(ev){if(!ev.target.closest(".search"))list.hidden=true});
d.addEventListener("keydown",function(ev){if(ev.key==="/"&&d.activeElement!==input&&!/input|textarea/i.test(d.activeElement.tagName)){ev.preventDefault();input.focus();input.select()}})
var asked=new URLSearchParams(location.search).get("q");if(asked){input.value=asked;run()}}
var nav=d.querySelector(".sidebar"),cur=d.querySelector(".sidebar a[aria-current]");if(nav&&cur)nav.scrollTop=Math.max(0,cur.offsetTop-nav.clientHeight/2);
var toc=d.querySelectorAll(".toc a");
if(toc.length&&"IntersectionObserver" in window){var by={};Array.prototype.forEach.call(toc,function(a){by[decodeURIComponent(a.getAttribute("href").slice(1))]=a});
var obs=new IntersectionObserver(function(es){es.forEach(function(en){if(!en.isIntersecting)return;Array.prototype.forEach.call(toc,function(a){a.classList.remove("active")});var a=by[en.target.id];if(a)a.classList.add("active")})},{rootMargin:"0px 0px -70% 0px"});
Object.keys(by).forEach(function(id){var h=d.getElementById(id);if(h)obs.observe(h)})}
})();
)js";

}  // namespace

std::string_view stylesheet() noexcept { return kStylesheet; }
std::string_view site_script() noexcept { return kScript; }

}  // namespace jage::editor::manual_site
