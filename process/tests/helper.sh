# Un ayudante que contesta por líneas, con la marca de $1.
mark=$1
printf '%s%s\n' "$mark" "${HELLO:-ready}"
while IFS= read -r line; do
    what=${line%% *}; rest=${line#* }
    case $what in
        echo) printf '%s%s\n' "$mark" "$rest" ;;
        slow) sleep 0.3; printf '%s%s\n' "$mark" "$rest" ;;
        noise) echo "this is noise"; echo "x${mark}not an answer"; printf '%safter the noise\n' "$mark" ;;
        last) printf '%sbye\n%snot whole' "$mark" "$mark"; exit 0 ;;
        die) exit 9 ;;
        hang) sleep 987655 ;;
    esac
done
exit 5
