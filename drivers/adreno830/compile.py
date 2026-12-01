import os
import json,subprocess,sys
from pathlib import Path
tree,src,out=Path(sys.argv[1]),Path(sys.argv[2]),Path(sys.argv[3])
rec=json.loads((tree/'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
COLD_OZ = {
    'NativeAdrenoSubmit.cpp',
    'Adreno830Start.cpp',
    'A830PowerState.cpp',
    'EldenAdreno830MetalBoard.cpp',
    'Adreno830Status.cpp',
    'NativeAdrenoPublish.cpp',
    'A830SelfTest.cpp',
    'A830Gmu.cpp',
    'A830Recovery.cpp',
    'A830Zap.cpp',
    'NativeAdrenoUserClient.cpp',
    'NativeAdrenoMemory.cpp',
    'A830Dcvs.cpp',
}
a=rec['arguments'];r=[];i=0
while i<len(a):
    v=a[i]
    if v==rec['file']: r.append(str(src))
    elif v=='-o': r+=['-o',str(out)]; i+=1
    elif v=='-I' and i+1<len(a) and not (Path(rec['directory'])/a[i+1]).is_dir(): i+=1
    elif v in('-MF','-MJ','-MT','-MQ'): i+=1
    elif v=='-Xclang' and i+1<len(a) and a[i+1].startswith('-W'): i+=1
    elif v.startswith('-O') and src.name in COLD_OZ: r.append('-Oz')
    elif not v.startswith('-W') and v not in('-MD','-MP','-MMD'): r.append(v)
    i+=1
U=os.environ.get('UNIXNU_DIR', '../UniXNU')
SMMU=os.environ.get('ARM_SMMU4K_DIR', os.path.join(U, 'kits/ArmSmmu4K'))
inc=['-I',str(src.parent),'-I',str(src.parent/'platform/sm8750'),'-I',U+'/kits/ArmSmmu4K','-I',SMMU,'-I',U+'/kits/AdrenoPM4','-I',U+'/drivers/AdrenoMetal','-I',str(tree/'.cache/xnu-work/osfmk')]
p=subprocess.run(r+['-mgeneral-regs-only']+inc,cwd=rec['directory'],capture_output=True,text=True); print(p.stdout[-3000:],p.stderr[-3000:]); sys.exit(p.returncode)
