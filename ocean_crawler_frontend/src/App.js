
import './App.css';
import {Map} from './Map';
import {Diagnostics} from './Diagnostics';
import { useState, useEffect } from 'react';
import 'leaflet/dist/leaflet.css';
function App() {
    const [gpsData, setgpsData] = useState(null);
    const [diagnosticsData, setDiagnosticsData] = useState(null);
    const [crawlerSelect, setCrawlerSelect] = useState(null)

  // 2. Manage the selected value state
  const [selectedValue, setSelectedValue] = useState(1);

  // 3. Handle selection changes
  const handleChange = (event) => {
    setSelectedValue(event.target.value);
  };

    useEffect(() => {
      const startFetching = async () => {
      const crawlerRequest = await fetch(`api/crawlers`);
      const obj = await crawlerRequest.json();
      let crawlers = [];
      for (const key of Object.keys(obj)) {
        crawlers.push({ value: obj[key], label: key })
      }
      setCrawlerSelect(crawlers);
      const response = await fetch('api/locationHistory/'+ selectedValue);
      const json = await response.json();
      setgpsData(json);
      const diagnosticsResponse = await fetch('api/diagnosticsHistory/'+ selectedValue);
      const diagnosticsJson = await diagnosticsResponse.json();
      setDiagnosticsData(diagnosticsJson);
    }
    startFetching();
  }, [selectedValue]);

  return (
        <>
        <div style={{ display: 'flex', flexDirection: 'row', gap: '10px' }}>
          <h1>Ocean Crawler</h1>
          { crawlerSelect != null &&
            <select
              id="fruit-select" 
              value={crawlerSelect.filter(crawler => crawler.value === Number(selectedValue))[0].value} 
              onChange={handleChange}
            >
              {crawlerSelect.map((option) => (
                <option key={option.value} value={option.value}>
                  {option.label}
                </option>
              ))}
            </select>
          }
      </div>
    <div className="App">
      {gpsData !== undefined && gpsData !== null && <Map gpsData={gpsData}/> }
      {diagnosticsData !== undefined && diagnosticsData !== null && <Diagnostics diagnostics={diagnosticsData}/> }
    </div>
    </>
  );
}

export default App;
