b=$1; n=$2
seq 1 $n | xargs -P 8 -I{} sh -c "r=\$(./$b 40 {} | tail -1); echo {} \$r" | awk -v b=$b '{t++; if($2!=1)d++; if($3>0)f++; if($4!=0)k++; if($2!=1||$3>0||$4!=0){if(n++<6)ex=ex" "$1}} END{printf "%-8s runs %d | out of step at the end %d | later taps fail %d | key left down %d | e.g. seeds%s\n",b,t,d,f,k,ex}'
