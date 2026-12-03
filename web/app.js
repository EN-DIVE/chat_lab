// app.js —— 登录页 + 在线列表 + 群聊
//
// 1. 注册/登录调 /api/register、/api/login，token 存 localStorage；
// 2. 刷新页面时带 token 调 /api/me 恢复登录状态；
// 3. 服务端返回的文字统一用 textContent 写入。
// 4. 登录后每 2 秒拉一次 /api/users，渲染在线用户；登出/401 时停止。
// 5. 第六步：登录后每 1 秒拉一次 /api/messages?after=，增量渲染群聊。

const TOKEN_KEY = "chat_lab_token"; // chat_lab_token--key，服务端给的token--value，这个直接存到localStorage里，这里取TOKEN_KEY作为chat_lab_token的别名

// 轮询相关状态
let myName = "";          // 当前登录的用户名，用来在列表里标“我”
let usersTimer = null;    // 定时器编号，setInterval 的句柄，登出时要 clear
let usersBusy = false;    // 上一轮请求还没回来时，跳过这一轮/api/users请求，避免请求堆积

// 群聊轮询状态
let msgAfter = 0;          // 已经拿到的最大消息id，下次只要大于after的server中g_message id编号
let msgTimer = null;       // 群聊轮询定时器编号
let msgBusy = false;       // 上一轮消息请求还没回来时跳过新一轮请求

const $ = (id) => document.getElementById(id);// 自定义查找函数，$("auth-box") = 去找页面上id="auth-box"的元素

function getToken() { 
    return localStorage.getItem(TOKEN_KEY) || ""; //没有就返回空字符串
}
function setToken(t) {
    if (t) 
        localStorage.setItem(TOKEN_KEY, t);
    else 
        localStorage.removeItem(TOKEN_KEY);//传空=登出，在仓库拿掉记录
}

// 与后端通信核心函数，统一请求：返回 { ok, status, data }
async function api(path, { method = "GET", body = null, auth = false } = {}) {//async 等待服务器回信，支持await function 工具函数 path 目标接口地址 method GET/POST 
    const headers = {};//{}表示header存的是对象的地址
    if (body !== null) headers["Content-Type"] = "application/json";//有body就要用json传
    if (auth) { //auth=true 代表这个请求需要身份，自动带上 Authorization: Bearer <token>
        const t = getToken();
        if (t) 
            headers["Authorization"] = "Bearer " + t;
    }

    let resp;//用来存服务器响应报文，是一个response对象
    try {
        resp = await fetch(path, { //fetch 发送请求报文，并且await服务器响应报文，把响应报文存到resp里
            method,
            headers,
            body: body === null ? undefined : JSON.stringify(body),//序列化 json对象变成字符串
        });
    } catch (e) { // 断网、服务没起来
        return { ok: false, status: 0, data: { error: { code: "NETWORK", message: "连不上服务端" } } };
    }

    let data = null;
    try { 
        data = await resp.json(); //json字符串转换成json对象，是需要时间的异步操作await
    } catch (e) { 
        data = null; // 响应不是 JSON 就当作空
    } 
    return { ok: resp.ok, status: resp.status, data }; //ok status，这些都是response类型的变量，是服务器传过来的状态码
}

// 服务端错误 -> 给用户看的中文
// 后端报错统一格式{"error":{"code":"xxx","message":"中文提示"}}
function errText(r) {
    if (r.data && r.data.error && r.data.error.message) //这些项都有，就直接输出服务端已经写好的中文报错提示
        return r.data.error.message;
    return "请求失败（HTTP " + r.status + "）";
}

//在msg框显示文字
function showMsg(text, ok = false) {
    const el = $("msg");//有一个id=msg的提示框，e1绑定这个框
    el.textContent = text || ""; 
    el.className = ok ? "msg ok" : "msg";//ok=true的时候，给它加上 ok 样式（绿色成功文字），默认红色错误。
}

//设置按钮繁忙：防止重复发很多请求给服务端，busy=true的时候，登录、注册、登出按钮禁用
function setBusy(busy) { 
    $("btn-login").disabled = busy;
    $("btn-register").disabled = busy;
    $("btn-logout").disabled = busy;
}

//切换页面：登陆成功，展示me-box，隐藏auth-box
function showLoggedIn(name) {
    myName = name; //记住自己是谁，列表里好标“我”
    $("me-name").textContent = name;//有一个me-name的文段要填
    $("auth-box").hidden = true;
    $("me-box").hidden = false;    //显示我是谁 已登录：xx
    $("users-box").hidden = false; //显示在线列表
    $("chat-box").hidden = false;  //显示群聊
    startUsersPolling();           //开始每2秒刷新在线列表
    startChatPolling();            //开始每1秒拉消息
}

////切换页面：未登录or登出，隐藏me-box，展示auth-box
function showLoggedOut() {
    myName = ""; //清掉“我”
    stopUsersPolling(); //停止在线列表轮询并清空列表
    stopChatPolling();  //停止消息轮询并清空消息
    $("users-box").hidden = true;
    $("chat-box").hidden = true;
    $("me-box").hidden = true;
    $("auth-box").hidden = false;
    $("password").value = "";//清空密码框
}

// ===== 在线列表 =====

// render渲染，把服务端返回的用户名数组画到 <ul> 里
function renderUsers(users) {
    const list = $("user-list");
    list.textContent = ""; //先清空旧列表，避免重复追加
    for (const name of users) {
        const li = document.createElement("li"); //每个用户一个 <li> list item
        li.textContent = name; 
        if (name === myName) {
            li.textContent = name + "（我）";
            li.className = "me";
        }
        list.appendChild(li);//把建好的li塞进<ul id="user-list">里面
    }
    $("users-count").textContent = "（" + users.length + " 人）";
}

// 更新在线列表
async function refreshUsers() {
    if (usersBusy) return; //上一轮还没回来（网络慢），跳过
    usersBusy = true; //请求开始，打开繁忙标记
    const r = await api("/api/users", { auth: true });
    usersBusy = false;//请求结束，关闭繁忙标记

    if (r.status === 401) { //token 失效：退回登录页，并停掉轮询
        setToken("");
        showLoggedOut();
        showMsg("登录已失效，请重新登录");
        return;
    }
    if (!r.ok || !r.data || !Array.isArray(r.data.users)) return; //有任何问题，这一轮跳过
    renderUsers(r.data.users);//把user渲染到页面
}

// 开启在线列表轮询
function startUsersPolling() {
    stopUsersPolling(); //先关掉旧定时器，防止重复开定时器
    refreshUsers();     //先立刻拉一次，不用等 2 秒
    usersTimer = setInterval(refreshUsers, 2000);//setInterval定时器（函数，毫秒）
}

// 停止在线列表轮询并清空列表
function stopUsersPolling() {
    if (usersTimer !== null) {
        clearInterval(usersTimer);//setInterval的配套关闭函数，传入之前拿到的 timer 编号，循环就停了
        usersTimer = null;
    }
    $("user-list").textContent = "";
    $("users-count").textContent = "";
}

// ===== 群聊 =====

// 秒级时间戳 HH:MM:SS
function formatTime(ts) {
    if (!ts) return "";
    return new Date(ts * 1000).toLocaleTimeString("zh-CN", { hour12: false });//24h制
}

// 把一条消息追加到列表底部
function appendMessage(m) {
    const box = $("msg-list");

    const div = document.createElement("div");
    div.className = "m" + (m.from === myName ? " mine" : ""); //自己的消息额外加mine类

    const who = document.createElement("span");//新建一个span对象，who指向它
    who.className = "who";//classname属性，相当于<span class="who"></span>，这样CSS.who就可以选中它
    who.textContent = m.from + ":";

    const time = document.createElement("span");
    time.className = "time";
    time.textContent = formatTime(m.ts);

    const text = document.createElement("span");
    text.className = "text";
    text.textContent = m.text; 

    div.appendChild(who);
    div.appendChild(time);
    div.appendChild(document.createElement("br"));
    div.appendChild(text);//发送者、时间、换行、文本放到div
    box.appendChild(div);//div加到box里
    box.scrollTop = box.scrollHeight; //新消息出现时自动滚到底
}

// 更新消息，增量拉取：只要 id > msgAfter 的消息
async function refreshMessages() {
    if (msgBusy) return; //上一轮还没回来，跳过
    msgBusy = true;
    const r = await api("/api/messages?after=" + msgAfter, { auth: true });
    msgBusy = false;

    if (r.status === 401) {
        setToken("");
        showLoggedOut();
        showMsg("登录已失效，请重新登录");
        return;
    }
    if (!r.ok || !r.data || !Array.isArray(r.data.messages)) return;

    //把消息渲染到页面
    for (const m of r.data.messages) appendMessage(m); //按顺序追加很多条拉取到的m
    if (typeof r.data.next === "number") msgAfter = r.data.next; //记下最大 id，在server端已经用next发过来
}

// 开启群聊轮询
function startChatPolling() {
    stopChatPolling();
    msgAfter = 0;          //重新登录后从头拉
    refreshMessages();     //先立刻拉一次
    msgTimer = setInterval(refreshMessages, 1000); //之后每1秒执行一次更新函数
}

// 停止群聊轮询并清空消息
function stopChatPolling() {
    if (msgTimer !== null) {//严格不等于，类型不会自动转换
        clearInterval(msgTimer);
        msgTimer = null;
    }
    msgAfter = 0;
    $("msg-list").textContent = "";
}

// 发送一条群聊消息
async function doSendMessage() { //async标记这是异步函数，函数内部可以写await
    const input = $("chat-input");
    const text = input.value.trim();//text存输入的文字
    if (!text) return;

    input.disabled = true;//发送期busy，禁用输入框
    const r = await api("/api/messages", { method: "POST", body: { text }, auth: true });
    input.disabled = false;

    if (r.status === 401) {
        setToken("");
        showLoggedOut();
        showMsg("登录已失效，请重新登录");
        return;
    }
    if (!r.ok) {
        showMsg(errText(r));
        return;
    }
    input.value = "";
    input.focus();//光标切回输入框
    await refreshMessages(); //马上拉一次，自己发的消息立刻出现，不用轮询1s
}

// 登录：成功后把 token 存起来
async function doLogin(name, password) {
    setBusy(true);//禁用所有按钮，等待与服务器通信，发送和接收报文
    const r = await api("/api/login", { method: "POST", body: { username: name, password } });//省略写法 password等价于password：password
    setBusy(false);

    if (!r.ok) {//请求失败
        showMsg(errText(r));//在msg框显示报错文字，默认ok=flase 红字
        return;
    }
    setToken(r.data.token);
    showMsg("");
    showLoggedIn(r.data.username);
}

// 注册：成功后直接接着登录，少让用户再输一次
async function doRegister(name, password) {
    setBusy(true);
    const r = await api("/api/register", { method: "POST", body: { username: name, password } });
    setBusy(false);

    if (!r.ok) {
        showMsg(errText(r));
        return;
    }
    showMsg("注册成功，正在登录…", true);
    await doLogin(name, password);
}

//登出：服务器和浏览器都要删记录
async function doLogout() {
    await api("/api/logout", { method: "POST", auth: true }); //服务端删掉这个token
    setToken("");//传空=登出，浏览器删掉这个token
    showLoggedOut(); //内部会停掉在线列表和群聊轮询
    showMsg("已退出登录", true);
}

// 页面刷新自动恢复登录态：有 token 就问服务端“我是谁”，token 失效就清掉
async function restore() {
    if (!getToken()) {
        showLoggedOut();
        return;
    }
    const r = await api("/api/me", { auth: true });// auth：true会自动带上token发报文
    if (r.ok && r.data && r.data.username) {//ok正常收到回信，有data且data里有username项
        showLoggedIn(r.data.username);//保持登陆状态，并开始拉在线列表+群聊
        return;
    }
    setToken("");
    showLoggedOut();
}

// 事件绑定：绑定表单提交事件
$("auth-form").addEventListener("submit", (e) => {
    e.preventDefault(); // 阻止表单默认刷新页面
    const name = $("username").value.trim();
    const pwd = $("password").value;
    if (!name || !pwd) {
        showMsg("用户名和密码都不能为空");
        return;
    }
    doLogin(name, pwd);
});

$("btn-register").addEventListener("click", () => {
    const name = $("username").value.trim();
    const pwd = $("password").value;
    if (!name || !pwd) {
        showMsg("用户名和密码都不能为空");
        return;
    }
    doRegister(name, pwd);
});

$("btn-logout").addEventListener("click", doLogout);

// 群聊输入框回车/点发送
$("chat-form").addEventListener("submit", (e) => {
    e.preventDefault();//阻止表单默认提交行为
    doSendMessage();
});

restore(); // 页面打开先尝试恢复登录态，前面都是定义一些函数脚本，这里才是开始执行的第一句话，先刷新！