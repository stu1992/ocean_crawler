import Table from '@mui/material/Table';
import TableBody from '@mui/material/TableBody';
import TableCell from '@mui/material/TableCell';
import TableContainer from '@mui/material/TableContainer';
import TableHead from '@mui/material/TableHead';
import TableRow from '@mui/material/TableRow';
import Paper from '@mui/material/Paper';

function createData(
  timestamp: number,
  uptime: number,
  averageTries: number,
  averageSat: number,
  averageWake: number,
  voltage: number,
  flags: number,
) {
  return { timestamp, uptime, averageTries, averageSat, averageWake, voltage, flags};
}

export function Diagnostics({diagnostics}) {
    let rows = diagnostics.map((x) => createData(x["lastLockTs"], x["uptime"], x['avgTry'], x['avgSat'], x['avgWake'], x['voltage'], x['flags'])).reverse();
  return (
    <TableContainer component={Paper}>
      <Table sx={{ minWidth: 650 }} size="small" aria-label="a dense table">
        <TableHead>
          <TableRow>
            <TableCell>timestamp</TableCell>
            <TableCell align="right">uptime</TableCell>
            <TableCell align="right">Average tries per lock</TableCell>
            <TableCell align="right">Average Satellites per try</TableCell>
            <TableCell align="right">Average wakes per lock</TableCell>
            <TableCell align="right">Battery voltage</TableCell>
            <TableCell align="right">Flags</TableCell>
          </TableRow>
        </TableHead>
        <TableBody>
          {rows.map((row) => (
            <TableRow
              key={row.id}
              sx={{ '&:last-child td, &:last-child th': { border: 0 } }}
            >
            <TableCell component="th" scope="row">
            {row.timestamp} ({new Date(row.timestamp * 1000).toLocaleString(undefined, {
                year: 'numeric',
                month: 'short',
                day: 'numeric',
                hour: '2-digit',
                minute: '2-digit',
                second: '2-digit',
                hour12: true // Set to false for 24-hour time
                })})
            </TableCell>
            <TableCell align="right">{row.uptime}</TableCell>
            <TableCell align="right">{row.averageTries}</TableCell>
            <TableCell align="right">{row.averageSat}</TableCell>
            <TableCell align="right">{row.averageWake}</TableCell>
            <TableCell align="right">{row.voltage}</TableCell>
            <TableCell align="right">{row.flags}</TableCell>
            </TableRow>
          ))}
        </TableBody>
      </Table>
    </TableContainer>
  );
}
