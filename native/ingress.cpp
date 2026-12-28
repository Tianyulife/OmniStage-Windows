// Native consumer of the existing source's message API.
// No access to another process or device here: one writer, one session mapping.
#include "audio.hpp"
#define PY_SSIZE_T_CLEAN
#include <Python.h>
namespace {
using Py=PyObject*;
struct Sink {
    Handle mapping,ready,stop;
    Ring* ring=nullptr;
    Py control=nullptr, credit=nullptr;
    U written=0,dropped=0,bytes=0;
    string problem;
    bool active=false;
    map<U,map<Key,State>> cache;
    ~Sink(){
        if(ring)UnmapViewOfFile(ring);
        // closeSink releases callback references before interpreter shutdown.
    }
    void open(const wstring& name){
        mapping.h=OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,name.c_str());
        ready.h=OpenEventW(EVENT_MODIFY_STATE,FALSE,(name+L".data").c_str());
        stop.h=OpenEventW(SYNCHRONIZE,FALSE,(name+L".stop").c_str());
        require(mapping&&ready&&stop,"Native session unavailable");
        ring=(Ring*)MapViewOfFile(mapping,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Ring));
        require(ring!=nullptr,"Audio mapping");
        active=true;
    }
    static string_view str(Py v){
        require(v&&PyUnicode_Check(v),"String required");
        auto p=PyUnicode_AsUTF8(v); require(p,"Invalid string");return p;
    }
    static U number(Py v){
        if(v&&PyLong_Check(v)){
            U n=PyLong_AsUnsignedLongLong(v);require(!PyErr_Occurred(),"Unsigned integer");return n;
        }
        auto s=str(v);U n=0;
        auto r=from_chars(s.data(),s.data()+s.size(),n);
        require(r.ec==errc()&&r.ptr==s.data()+s.size(),"Invalid number");return n;
    }
    static float scalar(Py v){
        require(v&&(PyFloat_Check(v)||PyLong_Check(v)),"Missing scalar");
        auto f=float(PyFloat_AsDouble(v));require(isfinite(f)&&!PyErr_Occurred(),"Bad scalar");return f;
    }
    static Py item(Py v,int i){return PyList_GET_ITEM(v,i);}
    static Py get(Py v,const char* key){return PyDict_GetItemString(v,key);}
    void consume(Py m,Py data){
        U id=number(get(m,"stream_id"));
        require(id&&id<UINT32_MAX,"Invalid stream");
        auto b=ring->reserve();
        if(str(get(m,"kind"))=="stream"){
            if(str(get(m,"event"))=="end"){
                cache.erase(id);
                if(b){b->stream=id;b->frames=b->count=0;ring->commit();SetEvent(ready);}
            }
            return;
        }
        Py rows=get(m,"rows");
        U n=number(get(m,"frames")), q=number(get(m,"qpc")), captured=number(get(m,"capture_qpc"));
        require(n>0&&n<=2048&&rows&&PyList_Check(rows)&&PyList_GET_SIZE(rows)<=64,"Invalid period");
        unsigned count=unsigned(PyList_GET_SIZE(rows));
        bool skip=!b||get(m,"state_only")==Py_True||now()>=ns(captured)+50000000;
        if(!skip){
            b->stream=id;b->frames=uint32_t(n);b->count=count;b->qpc=q;b->captured=captured;
            b->quantum=number(get(m,"quantum"));b->frame=number(get(m,"start_frame"));
        }
        const char* ptr=nullptr;size_t remaining=0;
        if(data!=Py_None){
            require(PyBytes_Check(data),"IPC bytes required");
            ptr=PyBytes_AS_STRING(data);remaining=PyBytes_GET_SIZE(data);
        }
        auto& states=cache[id];require(cache.size()<=8,"Domain limit");
        for(unsigned i=0;i<count;i++){
            auto row=item(rows,i);
            require(PyList_Check(row)&&PyList_GET_SIZE(row)==8,"Invalid object row");
            U host=number(item(row,0)),source=number(item(row,1)),type=number(item(row,2)),f=number(item(row,3));
            require(source<=UINT32_MAX&&type>0&&type<=UINT32_MAX&&!(type&(type-1))&&f<16,"Invalid object");
            Key key{host,unsigned(source),unsigned(type)};
            auto& s=states[key];require(states.size()<=4096,"State limit");
            if(f&1){s=State{};s.pos=s.volume=true;}
            if(f&2){s.gain=scalar(item(row,5));s.volume=true;}
            if(f&4){
                Py xyz=item(row,4);require(PyList_Check(xyz)&&PyList_GET_SIZE(xyz)==3,"Invalid position");
                s.x=scalar(item(xyz,0));s.y=scalar(item(xyz,1));s.z=scalar(item(xyz,2));s.pos=true;
            }
            if(!skip){
                bool empty=item(row,7)==Py_True;
                auto full=unsigned(f)|(s.volume?2u:0u)|(s.pos&&type==1?4u:0u);
                b->objects[i]={host,unsigned(source),unsigned(type),full,empty,s.x,s.y,s.z,s.gain,scalar(item(row,6))};
                auto dest=b->pcm+i*n;
                if(empty)memset(dest,0,n*4);
                else{require(remaining>=n*4,"IPC PCM truncated");memcpy(dest,ptr,n*4);ptr+=n*4;remaining-=n*4;}
            }
            if(f&8)states.erase(key);
        }
        if(skip){dropped++;return;}
        require(remaining==0,"Trailing IPC audio");
        ring->commit();SetEvent(ready);written++;bytes+=n*count*4;
    }
};
Sink sink;
Py start(Py,Py args){
    Py arg;
    if(!PyArg_ParseTuple(args,"U",&arg))return nullptr;
    wchar_t name[64]{};
    if(PyUnicode_GetLength(arg)!=48||PyUnicode_AsWideChar(arg,name,63)!=48)return PyErr_Format(PyExc_ValueError,"Invalid mapping name");
    try{require(!sink.ring,"Already started");sink.open(name);Py_RETURN_NONE;}
    catch(const exception& e){return PyErr_Format(PyExc_RuntimeError,"%s",e.what());}
}
Py bindSink(Py,Py args){
    Py ctrl,credit;if(!PyArg_ParseTuple(args,"OO",&ctrl,&credit))return nullptr;
    if(!sink.active||sink.control)return PyErr_Format(PyExc_RuntimeError,"Invalid binding");
    sink.control=Py_NewRef(ctrl);sink.credit=Py_NewRef(credit);Py_RETURN_NONE;
}
Py message(Py,Py args){
    Py msg,data;
    if(!PyArg_ParseTuple(args,"OO",&msg,&data))return nullptr;
    if(!sink.active||!sink.control)Py_RETURN_NONE;
    try{
        Py m=PyDict_Check(msg)?Sink::get(msg,"payload"):nullptr;
        if(m&&PyDict_Check(m)&&Sink::get(m,"kind")){
            auto k=Sink::str(Sink::get(m,"kind"));
            if(k=="quantum"||k=="stream"){
                sink.consume(m,data);
                return PyObject_CallNoArgs(sink.credit);
            }
        }
        return PyObject_CallObject(sink.control,args);
    }catch(const exception& e){PyErr_Clear();sink.problem=e.what();Py_RETURN_NONE;}
}
Py stats(Py,Py){
    return Py_BuildValue("{s:K,s:K,s:K}", "quanta",sink.written,"pcm_bytes",sink.bytes,"local_drops",sink.dropped);
}
Py stopping(Py,Py){
    if(!sink.problem.empty())return PyErr_Format(PyExc_RuntimeError,"%s",sink.problem.c_str());
    return PyBool_FromLong(WaitForSingleObject(sink.stop,0)==WAIT_OBJECT_0);
}
Py closeSink(Py,Py){
    sink.active=false;Py_CLEAR(sink.control);Py_CLEAR(sink.credit);Py_RETURN_NONE;
}
PyMethodDef methods[]={
    {"start",start,METH_VARARGS,nullptr},{"bind",bindSink,METH_VARARGS,nullptr},
    {"message",message,METH_VARARGS,nullptr},{"stats",stats,METH_NOARGS,nullptr},
    {"stopping",stopping,METH_NOARGS,nullptr},{"close",closeSink,METH_NOARGS,nullptr},{}
};
PyModuleDef module={PyModuleDef_HEAD_INIT,"ost_ingress",nullptr,-1,methods};
}
PyMODINIT_FUNC PyInit_ost_ingress(){return PyModule_Create(&module);}
