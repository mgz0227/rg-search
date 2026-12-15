static std::string gui_home_html() {
    return R"HTML(<!doctype html>
<html lang="zh-CN"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>rgs-native · 本地文件工具</title>
<style>
*{box-sizing:border-box}
body{margin:0;color:#202e39;background:#f5f7f8;font:15px/1.55 Inter,"Microsoft YaHei",system-ui,sans-serif}
main{max-width:990px;margin:0 auto;padding:36px 24px}
header,nav,.checks,footer{display:flex;align-items:center;gap:18px;flex-wrap:wrap}
header{justify-content:space-between;margin-bottom:28px}
h1,h2,p{margin:0}
h1{font:700 25px/1.3 "IBM Plex Mono",Consolas,monospace;letter-spacing:-1px}
h2{font-size:18px;margin-bottom:18px}
small,summary,.note,header span{color:#566878;font-size:13px}
nav{gap:26px;border-bottom:1px solid #d1dce0}
button,input,select{font:inherit}
button,summary{cursor:pointer}
nav button{background:none;color:#52626c;border:0;border-bottom:3px solid transparent;padding:0 2px 13px}
nav button[aria-pressed=true]{color:#006c62;font-weight:bold;border-color:#008477}
form{margin-top:20px;padding:28px;background:#fff;border:1px solid #dbe2e7;border-radius:12px}
.panes,.row{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}
.panes{gap:40px}
label,details{display:block;margin-bottom:15px;font-size:14px;font-weight:500}
input:not([type=checkbox]),select{width:100%;min-width:0;margin-top:6px;padding:10px 11px;border:1px solid #c5d1d9;border-radius:6px;background:#fff;color:#203342}
input::placeholder{color:#6b7d89}
input[type=checkbox]{accent-color:#00756b;margin:0 4px 0 0}
:focus-visible{outline:3px solid #59bfb0;outline-offset:2px}
.checks{gap:8px 18px}
.checks label{font-weight:400;cursor:pointer}
summary{font-weight:600;margin-bottom:12px}
.preview{margin:5px 0 12px;padding:13px 15px;background:#f0f6f5;border-radius:6px;color:#215853}
output,pre{display:block;white-space:pre-wrap;overflow-wrap:anywhere;font:14px/1.6 "IBM Plex Mono",Consolas,monospace}
output{margin-top:4px}
footer{margin-top:14px;padding-top:21px;border-top:1px solid #e1e7ea;justify-content:space-between}
#activity{margin-top:16px;overflow-wrap:anywhere}
progress{display:block;accent-color:#00756b;width:100%;height:10px;margin-top:6px}
#run{border:0;border-radius:7px;padding:11px 28px;background:#00756b;color:white;font-weight:600}
#run:hover{background:#005f57}
button:disabled{opacity:.6;cursor:wait}
#result{margin-top:16px;border-radius:8px;padding:18px;background:#e3f4ee;color:#175649}
#result.failed{background:#fff1e9;color:#893913}
pre{margin:8px 0 0}
[hidden]{display:none!important}
@media(max-width:720px){main{padding:22px 14px}form{padding:18px}.panes{grid-template-columns:1fr;gap:12px}nav{gap:18px}footer{gap:12px}#run{width:100%}.row{gap:10px}}
</style></head>
<body><main>
<header><h1>rgs-native</h1><span>)HTML" + html_escape(APP_VERSION) + R"HTML( · 本地文件工具</span></header>
<nav aria-label="任务类型">
  <button type="button" data-task="scan" aria-pressed="true">检索</button>
  <button type="button" data-task="dedupe" aria-pressed="false">独立去重</button>
  <button type="button" data-task="split" aria-pressed="false">TXT 分割</button>
</nav>
<form method="post" action="/run" data-cwd=")HTML" + html_escape(display_path(".")) + R"HTML(">
<input type="hidden" name="task" value="scan">
<div class="panes">
<section>
  <h2>输入</h2>
  <label><span id="pathsLabel">文件或目录</span><input required name="paths" placeholder="使用分号分隔多条路径"></label>
  <div data-for="scan">
    <label>关键词<input name="keywords" required placeholder="多个关键词用逗号分隔"></label>
    <label>检索字段<select name="field"><option>B</option><option>A</option><option>C</option><option value="ANY">全部字段</option></select></label>
    <div class="checks">
      <label><input type="checkbox" name="ignore_case">忽略大小写</label>
      <label><input type="checkbox" name="regex">正则表达式</label>
      <label><input type="checkbox" name="no_dedupe">保留重复行</label>
    </div>
  </div>
  <div data-for="dedupe" hidden>
    <label>排序内存总预算<input name="memory" value="512M"></label>
    <label>临时目录<input name="temp_dir" placeholder="默认使用输出目录"></label>
    <label><input type="checkbox" name="resume" checked>保存断点，使用相同设置继续</label>
  </div>
  <div data-for="split" hidden>
    <label>每份大小<input name="size" value="1G" required></label>
    <label id="topOnly"><input type="checkbox" name="no_recursive">只处理当前目录，跳过子目录</label>
    <p class="note">可填 500M、1.5G 或字节数。每个 TXT 独立分割，按原顺序保留完整行，超长单行单独保存。</p>
  </div>
  <details data-for="scan dedupe"><summary>更多设置</summary>
    <div class="row">
      <label>解析模式<select name="parse"><option value="urlpath">urlpath · 网址和端口</option><option value="url">url · 兼容选项</option><option value="simple">simple · 前两个冒号</option></select></label>
      <label>文件筛选<input name="glob" value="*.txt"></label>
      <label>线程数<input name="threads" type="number" min="0" value="0"><small id="threadsHint"></small></label>
      <label>最多输出条数<input name="limit" type="number" min="0" value="0"><small>0 表示不限</small></label>
    </div>
  </details>
</section>
<section>
  <h2>输出</h2>
  <label>输出目录<input name="output_dir" placeholder="留空使用当前工作目录"></label>
  <div data-for="scan dedupe">
    <label>文件名<input name="output" placeholder="rg_abc_results.csv"></label>
    <div class="row">
      <label>文件格式<select name="format"><option value="">自动识别</option><option value="csv">CSV</option><option value="txt">TXT</option><option value="jsonl">JSONL</option></select></label>
      <label>输出列<select name="columns">
        <option value="abc">A、B、C</option>
        <option value="ab" data-scan>A、B</option>
        <option value="a" data-scan>仅 A</option>
        <option value="b" data-scan>仅 B</option>
        <option value="full">完整列及来源</option>
      </select></label>
    </div>
  </div>
  <label data-for="split" hidden>文件名前缀<input name="prefix" placeholder="留空使用各自的原文件名"></label>
  <div class="preview"><small id="previewLabel">输出预览</small><output id="preview"></output></div>
  <p class="note" id="formatHint"></p>
</section>
</div>
<div id="activity" hidden><div id="stage" class="note" role="status"></div><progress aria-label="当前阶段进度"></progress></div>
<footer><span class="note" id="state">任务汇总保存在程序旁的 rgs-summary.log</span><button id="run" type="submit">开始检索</button></footer>
</form>
<section id="result" role="status" hidden><strong></strong><pre></pre></section>
</main>
<script>
const form = document.querySelector('form');
const fields = form.elements;
const byId = id => document.getElementById(id);
const modes = document.querySelectorAll('[data-task]');
const clean = text => text.trim().replace(/^"(.*)"$/, '$1');
const currentDir = form.dataset.cwd;
const separator = currentDir.includes('\\') ? '\\' : '/';
const join = (dir, name) => dir.replace(/[\\/]+$/, '') + separator + name;
const names = {scan:'检索', dedupe:'去重', split:'分割'};
const settings = {};
const sharedFields = ['paths', 'output_dir', 'output', 'format', 'columns', 'parse', 'glob', 'threads', 'limit'];
let splitInfo;
fields.paths.onchange = async () => {
    const source = clean(fields.paths.value);
    if (fields.task.value !== 'split' || !source) return;
    try {
        const response = await fetch('/split-info', {method:'POST', body:new URLSearchParams({source})});
        const info = await response.json();
        if (fields.task.value === 'split' && source === clean(fields.paths.value)) {
            splitInfo = {source, ...info};
            preview();
        }
    } catch { /* Keep the example visible while the path cannot be resolved. */ }
};
function preview() {
    const task = fields.task.value;
    const dir = clean(fields.output_dir.value);
    let path;
    if (task === 'split') {
        const source = clean(fields.paths.value);
        const info = splitInfo?.source === source ? splitInfo : null;
        const directory = info?.directory ?? (source !== '' && !/\.txt$/i.test(source));
        const input = source.replace(/[\\/]+$/, '');
        const file = input.split(/[\\/]/).pop() || '源文件.txt';
        const stem = file.replace(/(.+)\.[^.]+$/, '$1');
        const parent = input.slice(0, -file.length) || currentDir;
        const prefix = clean(fields.prefix.value).replace(/(.+)\.txt$/i, '$1');
        const name = directory ? (prefix ? prefix + '_' : '') + '原文件名' : prefix || stem;
        const output = dir || info?.output || join(parent, (directory ? file : stem) + '_split');
        path = join(output, name + '.part000001.txt');
        byId('topOnly').hidden = !!source && !directory;
        byId('previewLabel').textContent = directory ? '目录分片示例' : '首个分片示例';
        byId('formatHint').textContent = directory ?
            (fields.no_recursive.checked ? '只处理当前层的 TXT。' : '包含子目录中的 TXT，保留目录层级。') +
            '每个文件从 1 开始编号，跳过输出目录。' :
            '按序号生成 TXT。已有同名前缀的分片时，请更换目录或前缀。';
    } else {
        const custom = clean(fields.output.value);
        const ext = custom.match(/\.(csv|jsonl|txt)$/i);
        const fmt = fields.format.value || (ext ? ext[1].toLowerCase() : task === 'scan' ? 'csv' : 'txt');
        const full = fields.columns.querySelector('[value="full"]');
        full.disabled = fmt === 'txt';
        if (full.disabled && fields.columns.value === 'full') fields.columns.value = 'abc';
        const cols = fields.columns.value === 'full' ? 'abc' : fields.columns.value;
        const fallback = task === 'scan' ? 'rg_' + cols + '_results.' + fmt : 'rg_abc_deduped.' + fmt;
        fields.output.placeholder = fallback;
        let filename = custom || fallback;
        if (ext && ext[1].toLowerCase() !== fmt) filename = custom.slice(0, -ext[0].length) + '.' + fmt;
        if (!/\.[^./\\]+$/.test(filename)) filename += '.' + fmt;
        path = !dir && /[\\/]/.test(filename) ? filename : join(dir || currentDir, filename);
        fields.columns.disabled = task === 'dedupe' && fmt === 'txt';
        const names = cols.toUpperCase().split('');
        const hint = {txt:'每行写入 ' + names.join(':') + '。', csv:'UTF-8 CSV，含表头和 BOM。',jsonl:'每行写入一个 JSON 对象。'}[fmt];
        if (task === 'scan' && cols !== 'abc' && !fields.no_dedupe.checked)
            byId('formatHint').textContent = hint + (fmt === 'txt' ? '' : '仅输出 ' + names.join('、') + '。') +
                '去重仍按 A、B、C 判断。';
        else byId('formatHint').textContent = hint;
    }
    byId('preview').textContent = path;
}
function choose(task) {
    const previous = fields.task.value;
    if (task !== previous) {
        settings[previous] = Object.fromEntries(sharedFields.map(key => [key, fields[key].value]));
        for (const key of sharedFields) {
            const field = fields[key];
            field.value = settings[task]?.[key] ?? field.defaultValue ?? field.options[0].value;
        }
    }
    fields.task.value = task;
    for (const tab of modes) tab.setAttribute('aria-pressed', tab.dataset.task === task);
    for (const group of form.querySelectorAll('[data-for]')) {
        group.hidden = !group.dataset.for.split(' ').includes(task);
        for (const input of group.querySelectorAll('input,select')) input.disabled = group.hidden;
    }
    const split = task === 'split';
    byId('pathsLabel').textContent = split ? '输入 TXT 文件或目录' : '文件或目录';
    fields.paths.placeholder = split ? '填写一个文件或目录的路径' : '使用分号分隔多条路径';
    fields.output_dir.placeholder = split ? '默认保存在输入旁的同名 _split 目录' : '留空使用当前工作目录';
    for (const option of fields.columns.querySelectorAll('[data-scan]')) {
        option.hidden = option.disabled = task !== 'scan';
    }
    byId('threadsHint').textContent = task === 'scan' ? '0 使用 CPU 核数' : '0 使用单线程';
    byId('run').textContent = '开始' + names[task];
    byId('previewLabel').textContent = split ? '首个分片示例' : '输出预览';
    byId('result').hidden = true;
    preview();
}
for (const tab of modes) tab.onclick = () => choose(tab.dataset.task);
form.oninput = () => {
    byId('result').hidden = true;
    preview();
};
choose('scan');
form.onsubmit = async event => {
    event.preventDefault();
    const params = new URLSearchParams(new FormData(form));
    params.set('live', '1');
    const active = [...document.querySelectorAll('button,input,select')].filter(el => !el.disabled);
    for (const control of active) control.disabled = true;
    const result = byId('result');
    result.hidden = true;
    const activity = byId('activity');
    const bar = activity.querySelector('progress');
    bar.removeAttribute('value');
    byId('stage').textContent = '准备任务';
    activity.hidden = false;
    activity.scrollIntoView({block:'nearest'});
    const started = Date.now();
    const update = () => {
        const seconds = Math.floor((Date.now() - started) / 1000);
        const elapsed = seconds < 60 ? seconds + ' 秒' : Math.floor(seconds / 60) + ' 分 ' + seconds % 60 + ' 秒';
        byId('state').textContent = '正在' + names[fields.task.value] + '，用时 ' + elapsed;
    };
    update();
    const clock = setInterval(update, 1000);
    try {
        const final = await new Promise((resolve, reject) => {
            const request = new XMLHttpRequest();
            request.open('POST', '/run');
            let offset = 0, outcome;
            const read = () => {
                const text = request.responseText;
                let end;
                while ((end = text.indexOf('\n', offset)) >= 0) {
                    const event = JSON.parse(text.slice(offset, end));
                    offset = end + 1;
                    if ('ok' in event) { outcome = event; continue; }
                    byId('stage').textContent = event.progress;
                    if (event.total) {
                        bar.max = event.total;
                        bar.value = event.done;
                    } else bar.removeAttribute('value');
                }
            };
            request.onprogress = read;
            request.onerror = request.onabort = reject;
            request.onload = () => {
                read();
                if (outcome) resolve(outcome);
                else reject();
            };
            request.send(params);
        });
        result.classList.toggle('failed', !final.ok);
        result.querySelector('strong').textContent = names[fields.task.value] + (final.ok ? '完成' : '失败');
        result.querySelector('pre').textContent = final.message;
    } catch {
        result.classList.add('failed');
        result.querySelector('strong').textContent = '未收到任务结果';
        result.querySelector('pre').textContent = '请查看程序目录下的任务日志，确认任务状态。';
    } finally {
        clearInterval(clock);
        activity.hidden = true;
        for (const control of active) control.disabled = false;
        byId('state').textContent = '任务汇总保存在程序旁的 rgs-summary.log';
        result.hidden = false;
        result.scrollIntoView({block:'nearest'});
    }
};
</script></body></html>)HTML";
}
