import subprocess,sys
b=sys.argv[1]
tot=des=loop=0; bad=[]
for g in range(-400,601,10):
    o=subprocess.run([b,'9',str(g)],capture_output=True,text=True,timeout=20).stdout.split()
    tot+=1; sync,fl=int(o[-2]),int(o[-1])
    if not sync: des+=1; bad.append(g)
    if fl>=4: loop+=1
print(b,'gaps tested',tot,'| ends desynced',des,'| every later tap fails',loop); print('  desync at gaps(ms):',bad)
