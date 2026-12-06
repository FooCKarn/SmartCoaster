import matplotlib; matplotlib.use('Agg')
import matplotlib.pyplot as plt, matplotlib.dates as md
from matplotlib import font_manager as fm
import numpy as np, datetime as dt
for f in ['/root/.fonts/THSarabunNew-Regular.ttf','/root/.fonts/THSarabunNew-Bold.ttf']: fm.fontManager.addfont(f)
plt.rcParams.update({'font.family':'TH Sarabun New','font.size':15})
d={}
for tok in open('th.txt').read().split():
    i,t,h=map(int,tok.split('.')); d[i]=(t/10,h/10)
T0=dt.datetime(2026,12,5,14,0)  # bin 0, Bangkok time
lo,hi=62,350
idx=np.arange(lo,hi+1)
real=np.array([i in d for i in idx])
t=np.array([d[i][0] if i in d else np.nan for i in idx]); h=np.array([d[i][1] if i in d else np.nan for i in idx])
ti=np.interp(idx,idx[real],t[real]); hi_=np.interp(idx,idx[real],h[real])
x=[T0+dt.timedelta(minutes=5*int(i)) for i in idx]
miss=~real
# contiguous missing runs
runs=[];s=None
for k,m in enumerate(miss):
    if m and s is None:s=k
    if not m and s is not None: runs.append((s-1,k)); s=None
print([(x[a].strftime('%H:%M'),x[b].strftime('%H:%M')) for a,b in runs])
fig,ax=plt.subplots(2,1,figsize=(9,4.6),sharex=True,dpi=200)
for a,(yr,yi,lab,c) in zip(ax,[(t,ti,'อุณหภูมิห้อง (°C)','#1f4e79'),(h,hi_,'ความชื้นสัมพัทธ์ (%)','#2e7d32')]):
    thin0=T0+dt.timedelta(minutes=5*201); thin1=T0+dt.timedelta(minutes=5*219)
    a.axvspan(thin0,thin1,color='#cfd8dc',alpha=.6,lw=0)
    for p,q in runs: a.axvspan(x[p],x[q],color='#ffe0b2',alpha=.8,lw=0)
    a.plot(x,yr,color=c,lw=1.4)
    yim=np.where(miss|np.roll(miss,1)|np.roll(miss,-1),yi,np.nan)
    a.plot(x,yim,color='#e65100',lw=1.6,ls='--')
    a.set_ylabel(lab); a.grid(alpha=.3)
from matplotlib.patches import Patch; from matplotlib.lines import Line2D
ax[0].legend(handles=[Line2D([],[],color='#1f4e79',lw=1.4,label='ข้อมูลจริง (มัธยฐานทุก 5 นาที)'),
  Line2D([],[],color='#e65100',lw=1.6,ls='--',label='ค่าเติม (linear interpolation)'),
  Patch(color='#ffe0b2',label='ช่วงไม่มีข้อมูล'),Patch(color='#cfd8dc',label='เกตเวย์เก็บ 1 ใน 6 แถว')],
  loc='lower center',bbox_to_anchor=(0.5,1.02),ncol=4,fontsize=12,frameon=False)
ax[1].xaxis.set_major_formatter(md.DateFormatter('%H:%M',tz=None)); ax[1].xaxis.set_major_locator(md.HourLocator(interval=2))
ax[1].set_xlabel('เวลา (5 ธ.ค. 19:10 – 6 ธ.ค. 19:10 น.)')
fig.tight_layout(); fig.savefig('chart24h.png',dpi=200)
print('real bins',real.sum(),'of',len(idx), 'missing min',miss.sum()*5)
