#include "model.h"
#include "reports.h"
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <utility>

namespace {
using namespace Gdiplus;
using S=std::wstring;
constexpr int W=348, Header=62, Row=56, MaxHeight=350;
constexpr UINT_PTR Frame=0x4950, Save=0x4951;
enum Action { None, Settings, Pin, Close, Back, Theme, Alpha, Edge, Excerpt, Details, Jump };
struct Hit {
    RectF rect;
    Action action=None;
    S id;
    int option=0;
    bool operator==(const Hit& other)const {
        return action==other.action && id==other.id && option==other.option;
    }
};
struct Group {
    size_t root, lead;
    std::vector<size_t> children;
    int rank=0;
};
struct UI {
    bool settings=false, restorePin=false, tracking=false, pending=false, saveError=false, external=false;
    S selected;
    float scroll=0, target=0, maxScroll=0, lift=0;
    int height=MaxHeight;
    ULONGLONG previousFrame=0;
    std::vector<Hit> hits;
    Hit hover,down;
    std::map<S,int64_t> seen;
    std::map<S,size_t> order;
    std::vector<Group> groups;
    S summary;
    size_t hash=0;
} ui;

int64_t now() {
    FILETIME ft{}; GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t{};t.HighPart=ft.dwHighDateTime;t.LowPart=ft.dwLowDateTime;
    return static_cast<int64_t>(t.QuadPart/10000)-11644473600000LL;
}
S age(const Card& c) {
    if(c.updatedAt<=0)return L"时间未知";
    const auto s=std::max<int64_t>(0,(now()-c.updatedAt)/1000);
    if(s<10)return L"刚刚";
    if(s<60)return std::to_wstring(s/10*10)+L" 秒前";
    if(s<3600)return std::to_wstring(s/60)+L" 分钟前";
    return std::to_wstring(s/3600)+L" 小时前";
}
S shortId(const S& id){return id.substr(id.size()>4?id.size()-4:0);}
bool fresh(const App& app,const Card& c) {
    if(app.demo || ui.seen.empty() || c.state!=L"replied")return false;
    const auto it=ui.seen.find(c.id);
    return it==ui.seen.end() || it->second<c.updatedAt;
}
int rankOf(const App& a,const Card& c) {
    if(c.state==L"waiting")return 0;
    if(c.state==L"failed")return 1;
    if(c.state==L"active")return 2;
    if(fresh(a,c))return 3;
    if(c.state==L"stale")return 4;
    if(c.state==L"unknown")return 5;
    if(c.state==L"stopped")return 6;
    return 7;
}
const wchar_t* label(int rank) {
    static constexpr const wchar_t* names[]={L"等你确认",L"本轮失败",L"进行中",L"新结果",L"暂无更新",L"状态未知",L"已中断",L"本轮结束"};
    return names[rank];
}
void group(const App& a) {
    auto& cards=a.data.cards;
    auto& groups=ui.groups;groups.clear();
    std::map<S,size_t> ids;
    std::map<size_t,size_t> indexes;
    ui.external=false;
    if(ui.order.size()>384)ui.order.clear();
    for(size_t i=0;i<cards.size();i++){
        ui.external|=isReport(cards[i]);
        ids[cards[i].id]=i;
        ui.order.emplace(cards[i].id,ui.order.size());
    }
    for(size_t i=0;i<cards.size();i++) {
        size_t root=i;
        for(size_t n=0;n<cards.size();n++){
            auto p=ids.find(cards[root].parentId);
            if(p==ids.end())break;
            root=p->second;
            if(n+1==cards.size())root=i;
        }
        if(indexes.emplace(root,groups.size()).second)
            groups.push_back({root,root,{},rankOf(a,cards[root])});
        auto& g=groups[indexes[root]];
        if(i==root)continue;
        g.children.push_back(i);
        const int r=rankOf(a,cards[i]);
        if(r<3 && r<g.rank){g.lead=i;g.rank=r;}
    }
    std::stable_sort(groups.begin(),groups.end(),[&](const Group& l,const Group& r){
        if(l.rank!=r.rank)return l.rank<r.rank;
        return ui.order.at(cards[l.root].id)<ui.order.at(cards[r.root].id);
    });
    int need=0,busy=0,changed=0;
    bool found=false;
    for(auto& g:groups){
        need+=g.rank<2;busy+=g.rank==2;changed+=g.rank==3;
        if(cards[g.root].id==ui.selected)found=true;
    }
    if(!found)ui.selected.clear();
    ui.summary=std::to_wstring(groups.size())+L" 个会话";
    if(need)ui.summary+=L" · "+std::to_wstring(need)+L" 项需关注";
    if(changed)ui.summary+=L" · "+std::to_wstring(changed)+L" 项新结果";
    else if(busy)ui.summary+=L" · "+std::to_wstring(busy)+L" 项进行中";
    if(a.data.notice.empty()&&cards.empty())ui.summary=L"正在更新…";
    if(a.data.error)ui.summary=ui.external?L"Codex 暂时无法读取":L"暂时无法读取";
    if(a.cached)ui.summary=L"上次快照 · 正在更新…";
}
const Group* detailGroup(const App& a){
    if(!ui.selected.empty())for(auto& g:ui.groups)
        if(a.data.cards[g.root].id==ui.selected)return &g;
    return nullptr;
}
bool validThread(const S& id) {
    if(id.size()!=36)return false;
    for(size_t i=0;i<36;++i) {
        if(i==8||i==13||i==18||i==23) {if(id[i]!=L'-')return false;}
        else if(!iswxdigit(id[i]))return false;
    }
    return true;
}
void invalidate(const App& a) { if(a.hwnd)InvalidateRect(a.hwnd,nullptr,FALSE); }
void animate(const App& a) {
    if(!a.hwnd||!a.material.animate) {ui.scroll=ui.target;ui.lift=0;return;}
    ui.previousFrame=GetTickCount64();SetTimer(a.hwnd,Frame,16,nullptr);
}
void layout(App& a,bool transition) {
    int content=std::max(Row,static_cast<int>(ui.groups.size())*Row);
    if(ui.settings)content=278;
    else if(const auto* g=detailGroup(a))content=214+static_cast<int>(g->children.size())*36;
    ui.height=std::min(MaxHeight,Header+content+8);
    ui.maxScroll=static_cast<float>(std::max(0,content+Header+8-ui.height));
    ui.target=std::clamp(ui.target,0.f,ui.maxScroll);ui.scroll=std::clamp(ui.scroll,0.f,ui.maxScroll);
    if(a.hwnd)resizePanel(a,W,ui.height);
    ui.hits.clear();ui.hover={};
    if(transition){ui.lift=5;animate(a);}
    invalidate(a);
}
void page(App& a){ui.scroll=ui.target=0;layout(a,true);}
Color sys(int code) {const auto v=GetSysColor(code);return Color(255,GetRValue(v),GetGValue(v),GetBValue(v));}
Color fade(Color value,int alpha){return Color(static_cast<BYTE>(alpha),value.GetR(),value.GetG(),value.GetB());}
struct Palette {
    const bool dark,hc;
    Color fg,sub,sep,blue,raised,selected,hover;
    explicit Palette(const Material& m):dark(m.dark),hc(m.highContrast) {
        fg=hc?sys(COLOR_WINDOWTEXT):Color(dark?0xFFF6F6F8:0xFF17171A);
        sub=hc?fg:Color(dark?0xFFC6C6CF:0xFF51535B);
        sep=fade(fg,hc?144:dark?42:31);
        blue=hc?fg:Color(dark?0xFF81C1FF:0xFF005FC5);
        raised=hc?sys(COLOR_WINDOW):Color(dark?0x22FFFFFF:0xABFFFFFF);
        selected=hc?sys(COLOR_HIGHLIGHT):Color(dark?0xFF62636A:0xFFFFFFFF);
        hover=fade(fg,dark?35:16);
    }
    Color tone(int rank)const{
        if(hc)return fg;
        switch(rank){
        case 0:return Color(dark?0xFFFFBB59:0xFFA44F00);
        case 1:return Color(dark?0xFFFF8882:0xFFBC2A27);
        case 2:return blue;
        case 3:case 7:return Color(dark?0xFF69DF95:0xFF087441);
        default:return sub;
        }
    }
};

class Painter {
    Graphics& g;
    const App& a;
    const std::vector<Card>& cards;
    Palette p;
    FontFamily cjk{L"Microsoft YaHei UI"};
    FontFamily latin{L"Segoe UI"};
    Font regular{&cjk,12,FontStyleRegular,UnitPixel};
    Font caption{&cjk,11.5f,FontStyleRegular,UnitPixel};
    Font heading{&cjk,14,FontStyleBold,UnitPixel};
    Font brand{&latin,19,FontStyleBold,UnitPixel};
    Font strong{&cjk,13,FontStyleBold,UnitPixel};
    void line(float x,float y,float x2,float y2,Color col,float weight=1.5f) {
        Pen pen(col,weight);pen.SetLineCap(LineCapRound,LineCapRound,DashCapRound);
        g.DrawLine(&pen,x,y,x2,y2);
    }
    void dot(float x,float y,float size,Color col) {
        SolidBrush brush(col);g.FillEllipse(&brush,x-size/2,y-size/2,size,size);
    }
    void circle(float x,float y,float size,Color col,float w=1.5f) {
        Pen pen(col,w);g.DrawEllipse(&pen,x-size/2,y-size/2,size,size);
    }
    void rect(float x,float y,float w,float h,float radius,Color col,bool stroke=false) {
        if(w<=0||h<=0)return;
        auto d=std::min({2*radius,w,h});
        GraphicsPath path;
        path.AddArc(x,y,d,d,180.f,90.f);path.AddArc(x+w-d,y,d,d,270.f,90.f);
        path.AddArc(x+w-d,y+h-d,d,d,0.f,90.f);path.AddArc(x,y+h-d,d,d,90.f,90.f);path.CloseFigure();
        SolidBrush brush(col);g.FillPath(&brush,&path);
        if(stroke){Pen edge(p.sep,.85f);g.DrawPath(&edge,&path);}
    }
    void txt(const S& s,float x,float y,float w,float h,Color color,Font& f,
             StringAlignment align=StringAlignmentNear,bool wrap=false){
        if(w<=0||s.empty())return;
        SolidBrush brush(color);
        StringFormat fmt(StringFormat::GenericTypographic());
        fmt.SetFormatFlags(wrap?StringFormatFlagsLineLimit:StringFormatFlagsNoWrap);
        fmt.SetTrimming(StringTrimmingEllipsisCharacter);
        fmt.SetAlignment(align);fmt.SetLineAlignment(wrap?StringAlignmentNear:StringAlignmentCenter);
        g.DrawString(s.c_str(),static_cast<INT>(s.size()),&f,RectF(x,y,w,h),&fmt,&brush);
    }
    bool area(float x,float y,float w,float h,Action action,const S& id=L"",int option=0) {
        Hit hit{{x,y,w,h},action,id,option};ui.hits.push_back(hit);
        return ui.hover==hit || ui.down==hit;
    }
    void header(){
        bool back=ui.settings || !ui.selected.empty();
        if(back) {
            if(area(8,13,34,36,Back))dot(24,31,30,p.hover);
            line(27,25,21,31,p.blue,2);line(21,31,27,37,p.blue,2);
            txt(ui.settings?L"外观与操作":L"会话详情",42,10,155,41,p.fg,heading);
        } else {
            txt(L"Glance",18,7,75,26,p.fg,brand);
            txt(a.demo?L"示例":ui.external?L"Agents":L"Codex",90,11,66,23,p.sub,caption);
            txt(ui.summary,18,32,209,20,p.sub,caption);
        }
        if(ui.settings) {
            bool on=area(270,13,61,35,Back);
            rect(271,15,60,31,16,on?p.hover:fade(p.blue,29));
            txt(L"完成",271,14,60,32,p.blue,strong,StringAlignmentCenter);return;
        }
        auto controls=Color(p.dark?0x34FFFFFF:0xBFFFFFFF);
        rect(233,13,102,35,17.5f,p.hc?p.raised:controls,true);
        line(246,14,322,14,Color(p.dark?0x32FFFFFF:0xBFFFFFFF),.7f);
        if(area(234,13,33,35,Settings))dot(251,30.5f,30,p.hover);
        for(int i=0;i<3;i++) {
            float x=static_cast<float>(i==1?254:248+i),y=25.5f+i*5.f;
            line(244,y,x-2,y,p.fg,1.3f);line(x+2,y,258,y,p.fg,1.3f);
            circle(x,y,3.7f,p.fg,1.25f);
        }
        bool pinned=area(267,13,34,35,Pin);
        Color pin=a.pinned?p.blue:p.fg;
        if(pinned || a.pinned)dot(284,30.5f,30,pinned?p.hover:fade(pin,34));
        line(284,24,291,31,pin);line(285,25,279,28,pin);line(290,30,287,36,pin);
        line(279,28,287,36,pin);line(283,32,278,37,pin);
        if(area(301,13,34,35,Close))dot(317,30.5f,30,p.hover);
        line(313,26.5f,321,34.5f,p.fg);line(313,34.5f,321,26.5f,p.fg);
    }
    void symbol(float x,float y,int rank) {
        auto c=p.tone(rank);dot(x,y,28,fade(c,p.hc?0:p.dark?44:28));
        Pen pen(c,1.85f);pen.SetLineCap(LineCapRound,LineCapRound,DashCapRound);
        switch(rank){
        case 0:
            g.DrawBezier(&pen,x-3.4f,y-3,x-3,y-8,x+4.3f,y-7,x+3.5f,y-2.6f);
            g.DrawBezier(&pen,x+3.5f,y-2.6f,x+3,y-1,x,y-.9f,x,y+1.8f);dot(x,y+5.6f,2.3f,c);break;
        case 1:line(x,y-6,x,y+2,c,2);dot(x,y+5.5f,2.5f,c);break;
        case 2:
            g.DrawArc(&pen,x-6.7f,y-6.7f,13.4f,13.4f,38.f,282.f);
            line(x+5.3f,y-4,x+5.4f,y-7.5f,c);line(x+5.3f,y-4,x+1.6f,y-4,c);break;
        case 3:case 7:
            line(x-5.4f,y,x-1.5f,y+4,c,2.1f);line(x-1.5f,y+4,x+6,y-4.2f,c,2.1f);break;
        case 4:circle(x,y,13,c,1.65f);line(x,y-4,x,y,c);line(x,y,x+3,y+1.8f,c);break;
        case 6:line(x-2.7f,y-5,x-2.7f,y+5,c,2.3f);line(x+2.7f,y-5,x+2.7f,y+5,c,2.3f);break;
        default:for(int i=-1;i<=1;i++)dot(x+5*i,y,2.3f,c);break;
        }
    }
    void list(float top) {
        if(ui.groups.empty()){
            txt(a.data.error?L"读取失败，将自动重试":a.data.notice.empty()?L"正在查找本机会话…":L"近 24 小时没有可显示的会话",
                18,top,312,44,p.sub,regular);return;
        }
        for(size_t i=0;i<ui.groups.size();++i){
            const float y=top+static_cast<float>(i*Row);
            if(y+Row<Header || y>ui.height)continue;
            auto& group=ui.groups[i];
            const auto& c=cards[group.root];const auto& active=cards[group.lead];
            if(area(8,y,332,Row,Details,c.id))
                rect(8,y,332,Row,11,ui.down.action==Details&&ui.down.id==c.id?fade(p.blue,35):p.hover);
            symbol(32,y+28,group.rank);
            S name=c.title.empty()||c.title.find(L"未命名")==0?c.project+L" #"+shortId(c.id):c.title;
            S state=label(group.rank);
            if(group.root!=group.lead)state=L"子任务"+state;
            const float end=329.f-12.f*static_cast<float>(state.size());
            const bool kids=!group.children.empty();
            txt(name,56,y+5,end-61-(kids?30:0),23,p.fg,heading);
            if(kids)txt(L"+"+std::to_wstring(group.children.size()),end-35,y+6,27,21,p.sub,caption,StringAlignmentFar);
            txt(state,end-4,y+5,335-end,23,p.tone(group.rank),caption,StringAlignmentFar);
            S note=active.activity;
            if(a.progress && !active.progress.empty() && group.rank==2)note=active.progress;
            S who=a.demo||active.project.empty()||active.project==L"未知项目"?active.agent:active.project;
            if(who.size()>12){who.resize(11);if(IS_HIGH_SURROGATE(who.back()))who.pop_back();who+=L"…";}
            S text=note.empty()||note==state?who:(a.demo||!a.progress||isReport(active)?who+L" · "+note:note);
            auto when=age(active);
            float timeWidth=when.size()<3?30.f:when.size()<5?47.f:63.f;
            txt(text,56,y+28,267-timeWidth,21,p.sub,regular);
            txt(when,331-timeWidth,y+28,timeWidth,21,p.sub,caption,StringAlignmentFar);
            if(i+1<ui.groups.size())line(56,y+55.5f,330,y+55.5f,p.sep,.7f);
        }
    }
    void detail(const Group& item,float y) {
        const auto& c=cards[item.root];
        const auto& lead=cards[item.lead];
        symbol(32,y+14,item.rank);
        txt(c.title,56,y-1,274,42,p.fg,heading,StringAlignmentNear,true);
        txt(c.agent+L"  ·  "+(isReport(c)?L"MCP 上报":c.project)+L"  ·  #"+shortId(c.id),18,y+42,312,20,p.sub,regular);
        rect(13,y+70,322,91,14,p.raised);
        const bool useExcerpt=a.progress&&!lead.progress.empty();
        S what=lead.activity;
        if(useExcerpt)what=lead.progress;
        else if(!a.demo&&item.rank==4)what+=L"。暂时无法确定任务是否仍在运行。";
        else if(!a.demo&&!isReport(lead)&&lead.state==L"replied")what=L"本轮对话已结束，任务是否通过验收仍需核对。";
        else if(!a.demo&&item.rank==5)what=L"记录不足，无法判断本轮是否仍在运行。";
        txt(S(item.root!=item.lead?L"子任务 · ":L"")+label(item.rank)+(useExcerpt?L" · 进展摘录":L""),24,y+75,225,23,p.tone(item.rank),regular);
        txt(age(lead),254,y+75,68,23,p.sub,caption,StringAlignmentFar);
        txt(what,24,y+100,298,54,p.fg,regular,StringAlignmentNear,true);
        if(!a.demo && validThread(c.id)) {
            bool hover=area(16,y+169,145,33,Jump,c.id);
            rect(16,y+169,145,33,16,hover?p.hover:fade(p.blue,27));
            txt(L"回到 Codex  ↗",16,y+169,145,33,p.blue,strong,StringAlignmentCenter);
        } else txt(a.demo?L"示例数据 · 仅供预览":isReport(c)?L"请在来源应用中查看或确认":L"可按标题或编号定位",18,y+166,300,32,p.sub,regular);
        y+=210;
        for(auto index:item.children){
            const auto& kid=cards[index];int status=rankOf(a,kid);
            if(!a.demo && validThread(kid.id) && area(12,y,324,35,Jump,kid.id))rect(12,y,324,35,10,p.hover);
            line(18,y,330,y,p.sep,.7f);
            txt(L"↳  "+kid.title+L"  #"+shortId(kid.id),19,y,231,35,p.fg,regular);
            txt(label(status),248,y,82,35,p.tone(status),caption,StringAlignmentFar);y+=36;
        }
    }
    void segment(float y,const std::array<S,3>& labels,int current,Action act) {
        rect(18,y,312,34,11,p.hover);
        for(int i=0;i<3;i++) {
            const float x=21.f+102.f*i;
            const bool on=i==current;
            const bool over=area(x,y,102,34,act,L"",i);
            if(on||over)rect(x,y+3,102,28,8,on?p.selected:p.hover,on);
            txt(labels[i],x,y,102,34,p.hc&&on?sys(COLOR_HIGHLIGHTTEXT):p.fg,on?strong:regular,StringAlignmentCenter);
        }
    }
    void preferences(float y) {
        segment(y,{L"跟随系统",L"浅色",L"深色"},a.theme,Theme);
        txt(L"背景透明度",19,y+46,173,24,p.fg,strong);
        txt(a.material.solid?L"系统已限制":std::to_wstring(a.transparency)+L"%",165,y+46,164,24,p.sub,regular,StringAlignmentFar);
        const float point=30+288.f*(a.material.solid?0:a.transparency)/50.f;
        const float sy=y+86;
        line(30,sy,318,sy,p.sep,5);line(30,sy,point,sy,p.blue,5);
        const bool hover=!a.material.solid&&area(17,sy-17,314,34,Alpha);
        float thumb=hover?22.f:20.f;
        dot(point,sy+1,thumb+2,Color(0x2F151522));dot(point,sy,thumb,Color(0xFFFFFFFF));
        circle(point,sy,thumb,Color(0x21555555),.8f);
        txt(L"鼠标停留唤出",19,y+107,300,24,p.fg,strong);
        segment(y+137,{L"左侧中段",L"右侧中段",L"关闭"},a.edge?(a.left?0:1):2,Edge);
        txt(a.edge?L"停留片刻展开，移开收起。点图钉保持显示。":L"单击系统托盘中的 Glance 图标打开。",19,y+173,309,25,p.sub,caption);
        line(19,y+205,329,y+205,p.sep,.8f);
        txt(L"显示进展摘录",19,y+215,216,23,p.fg,strong);
        bool on=area(18,y+209,312,41,Excerpt);
        Color tint=a.progress?Color(0xFF27B858):Color(p.dark?0xFF666672:0xFFB8BAC2);
        rect(286,y+214,43,25,13,tint,on);
        dot(a.progress?316.5f:298.5f,y+226.5f,21,Color(0xFFFFFFFF));
        txt(ui.saveError?L"设置无法保存，仅本次运行有效。":L"仅本次运行有效。摘录可能包含敏感信息。",19,y+240,310,25,p.sub,caption);
    }
public:
    Painter(Graphics& graphics,const App& app):g(graphics),a(app),cards(a.data.cards),p(app.material){}
    void draw(){
        ui.hits.clear();
        const auto& m=a.material;
        const BYTE alpha=tintAlpha(m,a.transparency);
        auto top=m.dark?Color(alpha,44,45,51):Color(alpha,255,255,255);
        auto base=m.dark?Color(alpha,25,26,31):Color(alpha,242,244,249);
        g.SetCompositingMode(CompositingModeSourceCopy);
        g.Clear(p.hc?sys(COLOR_WINDOW):base);
        if(!p.hc){
            LinearGradientBrush glass(PointF(-2,-2),PointF(W+2,static_cast<float>(ui.height+2)),top,base);
            glass.SetWrapMode(WrapModeTileFlipXY);
            g.FillRectangle(&glass,0,0,W,ui.height);
        }
        g.SetCompositingMode(CompositingModeSourceOver);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        line(9,.6f,339,.6f,Color(m.dark?0x37FFFFFF:0xC0FFFFFF),1);
        header();
        g.SetClip(RectF(0,Header,W,static_cast<float>(ui.height-Header-6)));
        float topY=Header-std::round(ui.scroll)+std::round(ui.lift);
        if(ui.settings)preferences(topY);
        else if(auto* current=detailGroup(a))detail(*current,topY);
        else list(topY);
        if(ui.maxScroll>0 && ui.tracking) {
            float h=static_cast<float>(ui.height-Header-10);
            float track=std::max(18.f,h*h/(h+ui.maxScroll));
            rect(342,Header+(h-track)*ui.scroll/ui.maxScroll,3,track,1.5f,fade(p.sub,100));
        }
        g.ResetClip();
    }
};

// GDI+ works on a top-down, premultiplied buffer. Never draw text directly on
// the HWND: GDI would wipe the alpha that the window compositor needs.
struct Surface {
    int width=0,height=0;
    HDC dc=nullptr;
    HBITMAP dib=nullptr;
    HGDIOBJ old=nullptr;
    void* bits=nullptr;
    void reset(){
        if(dc&&old)SelectObject(dc,old);
        if(dib)DeleteObject(dib);
        if(dc)DeleteDC(dc);
        dc=nullptr;old=nullptr;dib=nullptr;bits=nullptr;
    }
    ~Surface(){reset();}
    bool allocate(int w,int h) {
        if(dib&&width==w&&height==h)return true;
        reset();if(w<=0||h<=0||w>8192||h>8192)return false;
        width=w;height=h;dc=CreateCompatibleDC(nullptr);
        BITMAPINFO info{};auto& head=info.bmiHeader;
        head.biSize=sizeof(head);head.biWidth=width;head.biHeight=-height;
        head.biPlanes=1;head.biBitCount=32;head.biCompression=BI_RGB;
        dib=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&bits,nullptr,0);
        if(!dc||!dib||!bits){reset();return false;}
        old=SelectObject(dc,dib);return old!=nullptr;
    }
    void render(const App& a) {
        Bitmap pixels(width,height,width*4,PixelFormat32bppPARGB,static_cast<BYTE*>(bits));
        Graphics g(&pixels);
        g.ScaleTransform(a.dpi/96.f,a.dpi/96.f);
        Painter(g,a).draw();
        g.Flush(FlushIntentionSync);
    }
} surface;

Hit hit(float x,float y){
    for(const auto& h:ui.hits) {
        if(y<Header && h.action>=Theme)continue;
        if(h.rect.Contains(x,y))return h;
    }
    return {};
}
void changeAlpha(App& a,float x) {
    if(a.material.solid)return;
    int level=std::clamp(static_cast<int>(std::lround((x-30)*50/288)),0,50);
    if(a.transparency!=level) {
        a.transparency=level;invalidate(a);ui.pending=true;
        if(a.hwnd)SetTimer(a.hwnd,Save,240,nullptr);
    }
}
void invoke(App& a,const Hit& h) {
    switch(h.action) {
    case Close:hidePanel(a);break;
    case Pin:pinPanel(a,!a.pinned);break;
    case Settings:openSettings(a);break;
    case Back:
        if(ui.settings) {
            ui.settings=false;pinPanel(a,ui.restorePin);
            if(ui.pending)saveOptions(a);
        } else ui.selected.clear();
        page(a);break;
    case Theme:
        a.theme=h.option;a.material=applyMaterial(a.hwnd,a.theme);
        optionsChanged(a);invalidate(a);break;
    case Edge:
        a.edge=h.option!=2;
        if(a.edge)a.left=h.option==0;
        optionsChanged(a);invalidate(a);break;
    case Excerpt:a.progress=!a.progress;optionsChanged(a);invalidate(a);break;
    case Details:
        ui.selected=h.id;
        if(detailGroup(a))page(a);else ui.selected.clear();
        break;
    case Jump:
        if(!a.demo && validThread(h.id)) {
            S uri=L"codex://threads/"+h.id;
            SHELLEXECUTEINFOW info{};info.cbSize=sizeof(info);
            info.fMask=SEE_MASK_FLAG_NO_UI;info.lpVerb=L"open";info.lpFile=uri.c_str();info.nShow=SW_SHOWNORMAL;
            if(ShellExecuteExW(&info))hidePanel(a);
            else {ui.selected.clear();ui.summary=L"无法跳转，请按标题查找";page(a);}
        }break;
    default:break;
    }
}
S preferenceDir() {
    PWSTR root=nullptr;
    if(FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&root)))return {};
    S path=S(root)+L"\\AgentGlance";CoTaskMemFree(root);return path;
}
size_t fingerprint(const App& a) {
    size_t value=0;
    auto mix=[&](size_t n){value^=n+0x9e3779b9+(value<<6)+(value>>2);};
    auto text=[&](const S& t){mix(std::hash<S>{}(t));};
    mix(a.pinned);mix(a.material.dark);mix(a.material.highContrast);mix(a.material.solid);
    mix(a.dpi);mix(a.demo);mix(a.progress);mix(a.cached);mix(a.data.error);text(a.data.notice);
    for(const auto& c:a.data.cards){
        text(c.id);text(c.parentId);text(c.title);text(c.project);text(c.state);text(c.activity);
        text(c.progress);text(age(c));mix(static_cast<size_t>(c.updatedAt));
    }
    return value;
}
} // namespace

void loadOptions(App& a) {
    auto root=preferenceDir();if(root.empty())return;
    auto file=root+L"\\panel.ini";
    auto get=[&](const wchar_t* key,int fallback){return static_cast<int>(GetPrivateProfileIntW(L"Glance",key,fallback,file.c_str()));};
    a.theme=std::clamp(get(L"Theme",0),0,2);a.transparency=std::clamp(get(L"Transparency",16),0,50);
    a.edge=get(L"Edge",1)!=0;a.left=get(L"Left",0)!=0;
}
void saveOptions(const App& a) {
    if(a.hwnd)KillTimer(a.hwnd,Save);
    ui.pending=false;
    auto root=preferenceDir();if(root.empty()){ui.saveError=true;return;}
    CreateDirectoryW(root.c_str(),nullptr);
    auto file=root+L"\\panel.ini";
    wchar_t values[128]{};
    swprintf_s(values,L"Theme=%d%cTransparency=%d%cEdge=%d%cLeft=%d%c",a.theme,0,a.transparency,0,int(a.edge),0,int(a.left),0);
    ui.saveError=!WritePrivateProfileSectionW(L"Glance",values,file.c_str());
}
void refreshUI(App& a,bool transition){
    const size_t hash=fingerprint(a);
    if(!transition && hash==ui.hash)return;
    ui.hash=hash;group(a);layout(a,transition);
}
void openSettings(App& a) {
    if(!ui.settings)ui.restorePin=a.pinned;
    ui.settings=true;pinPanel(a,true);page(a);
}
void shownUI(App& a){
    ui.order.clear();ui.selected.clear();ui.settings=false;ui.tracking=false;
    ui.scroll=ui.target=0;
    refreshUI(a,true);
}
void hiddenUI(App& a){
    if(!a.demo&&!a.cached&&!a.data.error&&!a.data.cards.empty()){
        ui.seen.clear();
        for(const auto& c:a.data.cards)ui.seen[c.id]=c.updatedAt;
    }
    if(ui.pending)saveOptions(a);
    if(a.hwnd)KillTimer(a.hwnd,Frame);
    ui.groups.clear();ui.hits.clear();ui.selected.clear();ui.down={};ui.hover={};ui.hash=0;
    ui.settings=false;ui.lift=0;surface.reset();
}
bool handleUI(App& a,UINT msg,WPARAM w,LPARAM l,LRESULT& result) {
    result=0;
    auto x=GET_X_LPARAM(l)*96.f/a.dpi,y=GET_Y_LPARAM(l)*96.f/a.dpi;
    switch(msg){
    case WM_ERASEBKGND:result=1;return true;
    case WM_PAINT:{
        PAINTSTRUCT ps{};auto dest=BeginPaint(a.hwnd,&ps);
        RECT r{};GetClientRect(a.hwnd,&r);
        if(surface.allocate(r.right,r.bottom)){
            surface.render(a);
            BitBlt(dest,0,0,r.right,r.bottom,surface.dc,0,0,SRCCOPY);
        }
        EndPaint(a.hwnd,&ps);return true;
    }
    case WM_MOUSEMOVE:{
        if(!ui.tracking){
            TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,a.hwnd,0};TrackMouseEvent(&track);ui.tracking=true;
        }
        if(ui.down.action==Alpha){changeAlpha(a,x);return true;}
        auto next=hit(x,y);if(!(next==ui.hover)){ui.hover=next;invalidate(a);}
        SetCursor(LoadCursorW(nullptr,next.action==None?IDC_ARROW:IDC_HAND));return true;
    }
    case WM_MOUSELEAVE:ui.hover={};ui.tracking=false;invalidate(a);return true;
    case WM_LBUTTONDOWN:
        ui.down=hit(x,y);if(ui.down.action!=None)SetCapture(a.hwnd);
        if(ui.down.action==Alpha)changeAlpha(a,x);
        invalidate(a);return true;
    case WM_LBUTTONUP:{
        auto current=ui.down;ui.down={};
        if(GetCapture()==a.hwnd)ReleaseCapture();
        if(current.action==Alpha)changeAlpha(a,x);
        else if(current==hit(x,y))invoke(a,current);
        if(IsWindowVisible(a.hwnd))invalidate(a);
        return true;
    }
    case WM_CAPTURECHANGED:ui.down={};return true;
    case WM_MOUSEWHEEL:
        ui.hover={};
        ui.target=std::clamp(ui.target-GET_WHEEL_DELTA_WPARAM(w)*56.f/WHEEL_DELTA,0.f,ui.maxScroll);
        if(ui.scroll!=ui.target) {animate(a);invalidate(a);}return true;
    case WM_TIMER:
        if(w==Save){saveOptions(a);return true;}
        if(w==Frame){
            ULONGLONG tick=GetTickCount64();
            const float progress=std::exp(-static_cast<float>(tick-ui.previousFrame)/37.f);
            ui.previousFrame=tick;
            ui.lift*=progress;ui.scroll=ui.target+(ui.scroll-ui.target)*progress;
            if(std::abs(ui.target-ui.scroll)<.48f && ui.lift<.48f) {
                ui.scroll=ui.target;ui.lift=0;KillTimer(a.hwnd,Frame);
            }
            invalidate(a);return true;
        }break;
    case WM_DESTROY:if(ui.pending)saveOptions(a);break;
    case WM_DWMCOMPOSITIONCHANGED:a.material=applyMaterial(a.hwnd,a.theme);invalidate(a);break;
    }
    return false;
}

Snapshot sampleData() {
    static const auto base=now();
    Snapshot result;result.notice=L"示例数据";
    auto add=[&](S id,S agent,S project,S title,S state,S activity,int seconds,S parent=L""){
        result.cards.push_back({id,parent,title,project,agent,state,activity,L"",base-seconds*1000});
    };
    add(L"9a32",L"Studio",L"Studio",L"打包 Windows 安装程序",L"waiting",L"覆盖旧版，还是保留两份？",180);
    add(L"14fe",L"Codex",L"Canvas",L"修复长截图的拼接错位",L"active",L"计划 2/4 · 验证不同缩放比例",5);
    add(L"28bd",L"Claude Code",L"Link",L"排查蓝牙重连超时",L"active",L"对比设备日志",16);
    add(L"02c9",L"Claude Code",L"Link",L"核对连接时序",L"replied",L"本轮结束",55,L"28bd");
    add(L"a84e",L"Claude Code",L"Link",L"比对固件版本",L"active",L"对比新旧固件",16,L"28bd");
    add(L"c021",L"Codex",L"Photos",L"批量生成相册缩略图",L"stale",L"上次开始生成缩略图",720);
    add(L"6cef",L"Studio",L"Studio",L"整理本周版本变更",L"replied",L"已返回变更清单",420);
    return result;
}

int diagnosticMode(const std::vector<std::wstring>& args){
    auto has=[&](const wchar_t* v){return std::find(args.begin(),args.end(),v)!=args.end();};
    const bool preview=args.size()>2 && args[1]==L"--preview";
    if(!has(L"--check") && !preview)return -1;
    App a;a.demo=true;a.dpi=192;a.data=sampleData();
    a.material.dark=has(L"dark");a.material.animate=false;
    shownUI(a);
    if(ui.groups.size()!=5 || ui.groups[2].children.size()!=2)return 2;
    if(has(L"settings"))openSettings(a);
    if(has(L"details"))invoke(a,{{},Details,L"28bd"});
    auto paint=[&]{
        if(!surface.allocate(W*2,ui.height*2))return false;
        surface.render(a);return true;
    };
    if(!paint())return 3;
    if(preview) {
        Bitmap frame(surface.width,surface.height,4*surface.width,PixelFormat32bppPARGB,static_cast<BYTE*>(surface.bits));
        CLSID png{0x557cf406,0x1a04,0x11d3,{0x9a,0x73,0,0,0xf8,0x1e,0xf3,0x2e}};
        return frame.Save(args[2].c_str(),&png,nullptr)==Ok?0:4;
    }
    if(hit(100,90).action!=Details || hit(251,30).action!=Settings)return 5;
    invoke(a,hit(251,30));if(!paint()||hit(120,148).action!=Alpha)return 6;
    changeAlpha(a,318);if(a.transparency!=50)return 7;
    ui.pending=false;invoke(a,hit(300,31));if(!paint() || ui.settings)return 8;
    invoke(a,hit(100,190));if(!paint()||ui.selected!=L"28bd")return 9;
    a.demo=false;
    hiddenUI(a);a.data.cards[1].state=L"replied";a.data.cards[1].updatedAt+=9000;
    shownUI(a);
    if(!fresh(a,a.data.cards[1]))return 10;
    Inbox reports;
    Card event;
    std::string message=R"({"agent":"Build","session":"demo","title":"核对产物","state":"waiting","activity":"保留两个版本吗？"})";
    if(!parseReport(message.data(),message.size(),event)||!isReport(event))return 11;
    reports.accept(event,1000);
    reports.merge(a.data,1010);
    refreshUI(a);
    if(!ui.external||ui.groups.size()!=6||ui.groups[0].rank!=0)return 12;
    event.state=L"active";
    reports.accept(event,2000);
    reports.merge(a.data,2020);
    if(a.data.cards.size()!=8||a.data.cards.back().state!=L"active")return 13;
    reports.merge(a.data,182000);
    if(a.data.cards.back().state!=L"stale")return 14;
    reports.merge(a.data,86402000);
    if(a.data.cards.size()!=7)return 15;
    return 0;
}
