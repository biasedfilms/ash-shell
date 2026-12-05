# Run with ash-shell examples/session.ash.
NAME=Ash
export NAME
printf '%s\n' "$NAME"
printf '%s\n' beta alpha | sort
false || echo recovered
sleep 1 &
wait "$!"
