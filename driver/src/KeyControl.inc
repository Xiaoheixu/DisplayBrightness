// Driver-level per-display keyboard brightness.
//
// macOS delivers the Apple keyboard brightness keys as HID keyboard events
// (usage page AppleVendorKeyboard 0xFF01 usages 0x20/0x21, or Consumer page
// 0x0C usages 0x6F/0x70). With one external display macOS routes the key to
// the synthetic brightness control published by this driver. With several
// external displays it does not route the key to any of them.
//
// This file adds the missing piece inside the driver:
//   1. Intercept the brightness-key keyboard event in IOHIDEventService before
//      it is handed to user space.
//   2. Read the current pointer location from IOHIDSystem's shared event state
//      and find the registered screen (IOGraphicsDevice/IOFramebuffer) under it.
//   3. Match that framebuffer to the hardware slot that already owns the
//      display's DDC/CI interface and queue a one-step brightness change.
//
// With a single brightness-capable display the event is forwarded unchanged so
// macOS keeps its native key handling and OSD. With two or more the event is
// consumed after the driver applies the step to the selected display.

namespace {
using DispatchKeyboardEvent=void (*)(void *,AbsoluteTime,UInt32,UInt32,UInt32,UInt8,UInt8,UInt8,IOOptionBits);
DispatchKeyboardEvent originalDispatchKeyboardEvent=nullptr;
IOService *keyboardHidSystem=nullptr;
bool keyboardHookReady=false;

// IOHIDSystem's private evScreen array entry (IOHIDFamily ev_private.h).
struct DBEvScreen {
 void *instance;          // IOGraphicsDevice * (the registered IOFramebuffer)
 IOGBounds *displayBounds;
 IOGBounds *desktopBounds;
 pid_t creator_pid;
 IOGBounds scratch[2];
};

int brightnessKeyDirection(UInt32 page,UInt32 usage){
 if(page==0x0c){ // HID Consumer
  if(usage==0x6f)return 1;   // Display Brightness Increment
  if(usage==0x70)return -1;  // Display Brightness Decrement
 }else if(page==0xff00){ // AppleVendorTopCase
  if(usage==0x0004)return 1; // BrightnessUp
  if(usage==0x0005)return -1;// BrightnessDown
 }else if(page==0xff01){ // AppleVendorKeyboard
  if(usage==0x0020)return 1; // Brightness_Up
  if(usage==0x0021)return -1;// Brightness_Down
 }
 return 0;
}

unsigned keyboardBrightnessDisplays(){
 unsigned count=0;
 for(auto &c:hardwareSlots){
  if(c.display && c.frame && c.initialized && !c.retiring && !c.reclaiming && !c.terminal && !c.display->isInactive())count++;
 }
 return count;
}

IOHIDSystem *keyboardHid(){
 if(keyboardHidSystem)return OSDynamicCast(IOHIDSystem,keyboardHidSystem);
 auto *matching=IOService::serviceMatching("IOHIDSystem");
 if(!matching)return nullptr;
 auto *iterator=IOService::getMatchingServices(matching);
 matching->release();
 if(!iterator)return nullptr;
 IOService *found=nullptr;
 while(auto *service=OSDynamicCast(IOService,iterator->getNextObject())){
  if(service){service->retain();found=service;break;}
 }
 iterator->release();
 if(!found)return nullptr;
 keyboardHidSystem=found;
 return OSDynamicCast(IOHIDSystem,found);
}

bool slotMatchesFrame(HardwareSlot *c,void *instance){
 if(!c || !c->frame || !instance)return false;
 return static_cast<void *>(c->frame)==instance;
}

HardwareSlot *keyboardSlotUnderCursor(){
 auto *hid=keyboardHid();
 if(!hid || !hid->evg)return nullptr;
 IOGPoint p;
 p.x=hid->evg->cursorLoc.x;p.y=hid->evg->cursorLoc.y;
 int screenCount=hid->screens;
 if(screenCount<=0 || !hid->evScreen)return nullptr;
 auto *screens=reinterpret_cast<DBEvScreen *>(const_cast<void *>(static_cast<const volatile void *>(hid->evScreen)));
 if(screenCount>64)screenCount=64;
 for(int i=0;i<screenCount;i++){
  auto *bounds=screens[i].desktopBounds;
  if(!bounds)continue;
  if(p.x>=bounds->minx && p.x<=bounds->maxx && p.y>=bounds->miny && p.y<=bounds->maxy){
   for(auto &c:hardwareSlots)
    if(slotMatchesFrame(&c,screens[i].instance))return &c;
   break;
  }
 }
 return nullptr;
}

bool handleBrightnessKey(UInt32 page,UInt32 usage,UInt32 value){
 int direction=brightnessKeyDirection(page,usage);
 if(!direction)return false;
 if(!enabled() || !hardwareRequested || bootSettings.getOnly)return false;
 // Keep macOS's native single-display handling (and its OSD) unchanged.
 if(keyboardBrightnessDisplays()<2)return false;
 if(!value)return true; // consume the matching key-up
 HardwareSlot *slot=keyboardSlotUnderCursor();
 if(!slot || !slot->initialized || slot->terminal || slot->retiring || slot->reclaiming)return false;
 unsigned current=0;
 IOLockLock(hardwareQueue);
 if(slot->requests.pending)current=slot->requests.desired;
 else dbstate::percent(true,slot->verifiedCurrent,slot->verifiedMaximum,current);
 IOLockUnlock(hardwareQueue);
 const unsigned step=100/16;
 unsigned target;
 if(direction>0)target=(current+step>100)?100:current+step;
 else target=(current>step)?current-step:0;
 FrameScope frame(slot->display);
 if(!frame.valid(slot->display))return false;
 bool queued=queueHardware(slot->display,frame.frameService,target,false);
 if(dbBootLogEnabled)
  IOLog("DisplayBrightness DBKEY display=%llu direction=%d current=%u target=%u queued=%d\n",
        slot->display->getRegistryEntryID(),direction,current,target,queued);
 return true;
}

void dispatchKeyboardEvent(void *self,AbsoluteTime ts,UInt32 page,UInt32 usage,UInt32 value,UInt8 pressCount,UInt8 longPress,UInt8 clickSpeed,IOOptionBits options){
 // Diagnostic: show the raw HID usage of F1/F2 and of every brightness usage.
 // This is intentionally unconditional and only runs for those few keys.
 if((page==0x07 && (usage==0x3a || usage==0x3b)) || brightnessKeyDirection(page,usage)!=0){
  auto *hid=keyboardHid();
  int screens=hid?hid->screens:-1;
  int cursorX=0,cursorY=0;
  if(hid && hid->evg){cursorX=hid->evg->cursorLoc.x;cursorY=hid->evg->cursorLoc.y;}
  HardwareSlot *slot=keyboardSlotUnderCursor();
  IOLog("DisplayBrightness DBKEYPROBE page=0x%x usage=0x%x value=%u displays=%u screens=%d cursor=%d,%d slot=%d\n",
        page,usage,value,keyboardBrightnessDisplays(),screens,cursorX,cursorY,slot?1:0);
 }
 if(handleBrightnessKey(page,usage,value))return;
 if(originalDispatchKeyboardEvent)
  originalDispatchKeyboardEvent(self,ts,page,usage,value,pressCount,longPress,clickSpeed,options);
}

void hidLoaded(void *,KernelPatcher &patcher,size_t id,mach_vm_address_t address,size_t size){
 if(id!=hidFamily.loadIndex)return;
 if(!hardwareRequested || bootSettings.getOnly || !keyboardControlRequested)return;
 KernelPatcher::RouteRequest request={
  "__ZN17IOHIDEventService21dispatchKeyboardEventEyjjjhhhj",
  dispatchKeyboardEvent,originalDispatchKeyboardEvent};
 if(!patcher.routeMultiple(id,&request,1,address,size)){
  IOLog("DisplayBrightness: keyboard route failed error=%u\n",static_cast<unsigned>(patcher.getError()));
  patcher.clearError();return;
 }
 keyboardHookReady=true;
 auto *root=IOService::getServiceRoot();
 if(root)root->setProperty("DisplayBrightnessKeyboardControl","per-display-pointer");
 if(dbBootLogEnabled)IOLog("DisplayBrightness: per-display keyboard route ready\n");
}
}
